# SPDX-License-Identifier: Apache-2.0
"""Verify actual NTFS VFS reads and zero writes on disposable AHCI/NVMe disks.

External mkntfs/ntfscp/sgdisk/debugfs tools are separate host processes only.
The source image and production kernel are never modified by this runner.
"""
import argparse
import binascii
import uuid
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command, run
from ntfs_fixture import p2_volume, p3_volume
from ntfs_metadata_fixture import legacy_log, record, attributes, record_size
from ntfs_windows_log_fixture import windows_log
from ntfs_mft_fixture import attribute_list_mft
from ntfs_windows_image import partition as windows_partition


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def boot_kernel(image, work, kernel):
    """Replace both copies and the binding when the existing image uses ext4."""
    with image.open("rb") as source:
        source.seek(512)
        header = source.read(512)
        assert header[:8] == b"EFI PART"
        source.seek(struct.unpack_from("<Q", header, 72)[0] * 512)
        table = source.read(128 * 128)
    parts = [(table[i:i + 16].hex(), *struct.unpack_from("<QQ", table, i + 32))
             for i in range(0, len(table), 128) if any(table[i:i + 16])]
    esp = next(p for p in parts if p[0] == "28732ac11ff8d211ba4b00a0c93ec93b")
    volume = str(image) + "@@" + str(esp[1] * 512)
    ext4 = next((p for p in parts if p[0] == "af3dc60f838472478e793d69d8477de4"), None)
    if ext4:
        root = work / "root-edit.img"
        with image.open("rb") as source, root.open("wb") as output:
            source.seek(ext4[1] * 512)
            remaining = (ext4[2] - ext4[1] + 1) * 512
            while remaining:
                chunk = source.read(min(4 * 1024 * 1024, remaining))
                assert chunk
                if not any(chunk):
                    output.seek(len(chunk), 1)
                else:
                    output.write(chunk)
                remaining -= len(chunk)
            output.truncate()
        for command in ("rm /system/kernel.krl", "write " + str(kernel) + " /system/kernel.krl"):
            result = subprocess.run(["debugfs", "-w", "-R", command, str(root)], capture_output=True)
            assert result.returncode == 0, result.stderr
        actual = subprocess.check_output(["debugfs", "-R", "cat /system/kernel.krl", str(root)],
                                         stderr=subprocess.DEVNULL)
        assert actual == kernel.read_bytes()
        spec = importlib.util.spec_from_file_location("ntfs_test_images", ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = images
        spec.loader.exec_module(images)
        descriptor = work / "root_binding.bin"
        run("mcopy", "-o", "-i", volume, "::/" + images.ROOT_BINDING_PATH, descriptor)
        binding = images.parse_root_binding(descriptor.read_bytes())
        size, checksum = images.file_fingerprint(kernel)
        descriptor.write_bytes(images.root_binding(binding["disk_guid"], binding["root_guid"], binding["esp_guid"],
                                                   binding["filesystem_uuid"], size, checksum))
        images.copy_partition(root, image, ext4[1] * 512)
        root.unlink()
        run("mcopy", "-o", "-i", volume, descriptor, "::/" + images.ROOT_BINDING_PATH)
    run("mcopy", "-o", "-i", volume, kernel, "::/system/kernel.krl")


def gpt_4kn(disk, partition_bytes):
    # Original GPT construction. The host partitioning tool treats a plain
    # file as 512-byte sectors; the emulated device really uses 4096 bytes.
    sector=4096;total=disk.stat().st_size//sector;first=1024*1024//sector
    table=bytearray(128*128)
    table[:16]=uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7').bytes_le
    table[16:32]=uuid.uuid4().bytes_le
    struct.pack_into('<QQQ',table,32,first,first+partition_bytes//sector-1,0)
    name='NTFS'.encode('utf-16-le');table[56:56+len(name)]=name
    disk_guid=uuid.uuid4().bytes_le;crc=binascii.crc32(table)
    def header(where,alternate,entries):
        h=bytearray(sector)
        struct.pack_into('<8sIIIIQQQQ16sQIII',h,0,b'EFI PART',0x10000,92,0,0,where,alternate,
                         6,total-6,disk_guid,entries,128,128,crc)
        struct.pack_into('<I',h,16,binascii.crc32(h[:92]))
        return h
    mbr=bytearray(sector);mbr[446+4]=0xee;struct.pack_into('<II',mbr,446+8,1,total-1);mbr[510:512]=b'\x55\xaa'
    with disk.open('r+b') as f:
        for where,value in ((0,mbr),(sector,header(1,total-1,2)),(2*sector,table),
                            ((total-5)*sector,table),((total-1)*sector,header(total-1,1,total-5))):
            f.seek(where);f.write(value)


def fixture(work, experimental=False, metadata=False, recovery=False, windows_recovery=False, sector_size=512,
            mft_list=False, terminal_forget=False):
    files = {"resident.txt": b"NTFS resident fixture\n",
             "nonresident.bin": bytes((i * 79 + 17) % 256 for i in range(12000)),
             "中文-🌟.txt": "只读 NTFS\n".encode()}
    files.update({f"index-fixture-{i:03d}.txt": str(i).encode() for i in range(40)})
    binary = work/'metadata-host'
    if recovery and not windows_recovery:
        core = ROOT/'OpenXJ380/driver/fs/ntfs'
        run('g++','-std=c++17','-O2','-I',core,
            *(core/name for name in ('native.cpp','names.cpp','journal.cpp','write.cpp','recovery.cpp','recovery_actions.cpp')),
            ROOT/'tests/native_ntfs_metadata_harness.cpp','-o',binary)
    result = [];partitions={}
    for name in ("ahci", "nvme"):
        # QEMU 6.2's IDE model only exposes 512-byte logical blocks. Keep the
        # SATA regression and exercise actual 4Kn geometry on the NVMe path.
        logical=512 if name=='ahci' else sector_size
        if logical not in partitions:
            partition=work/f'ntfs-{logical}.img'
            with partition.open('wb') as output:output.truncate(62*1024*1024)
            run('mkntfs','-F','-Q','-s',str(logical),'-c','4096',partition,
                stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            for number,(filename,content) in enumerate(files.items()):
                source=work/f'source-{number}';source.write_bytes(content)
                run('ntfscp',partition,source,'/'+filename,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
            if mft_list:
                partition.write_bytes(attribute_list_mft(partition.read_bytes(),nonresident_list=True,
                                                        bitmap_resident=True,full_extensions=True,full_base=True))
            if experimental and not metadata:partition.write_bytes(legacy_log(partition.read_bytes()))
            if recovery and not windows_recovery:
                output=subprocess.check_output([str(binary),str(partition),'prepare-recovery','flush:6','persist'])
                assert b'"result":-5' in output,output
            partitions[logical]=partition
        partition=partitions[logical]
        disk = work / (name + ".img")
        with disk.open("wb") as output:
            output.truncate(64 * 1024 * 1024)
        if logical==4096:
            gpt_4kn(disk,partition.stat().st_size)
        else:
            last = 2048 + partition.stat().st_size // 512 - 1
            run("sgdisk", "--clear", f"--new=1:2048:{last}", "--typecode=1:0700", disk,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with disk.open("r+b") as output, partition.open("rb") as source:
            output.seek(1024 * 1024)
            if windows_recovery:
                source,_=windows_log(partition.read_bytes(),version=2 if name=='nvme' else 1,
                                     outcome='forgotten' if terminal_forget else 'active' if name=='nvme' else 'committed',
                                     tables=True,wrap=True,tail=True,filename='resident.txt')
                output.write(source)
            elif name == "nvme" and not metadata and sector_size==512 and not mft_list:
                output.write(p3_volume() if experimental else p2_volume())
            else:
                shutil.copyfileobj(source, output)
        result.append(disk)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--experimental-write', action='store_true', help='overwrite only disposable test data')
    parser.add_argument('--metadata-write', action='store_true', help='exercise bounded metadata transactions')
    parser.add_argument('--metadata-recovery', action='store_true', help='start both data volumes with a committed dirty log')
    parser.add_argument('--windows-recovery', action='store_true', help='recover constructed packed LFS 1.1/2.0 redo/undo logs')
    parser.add_argument('--windows-terminal-forget',action='store_true',
                        help='recover ordinary Windows terminal FORGET records without a separate COMMIT')
    parser.add_argument('--sector-size',type=int,choices=(512,4096),default=512,
                        help='actual NVMe logical sector; AHCI remains 512 for QEMU 6.2 compatibility')
    parser.add_argument('--attribute-list',action='store_true',help='fragment MFT DATA and BITMAP into full extension records')
    parser.add_argument('--mft-growth', action='store_true', help='grow MFT/bitmap through actual VFS creates')
    parser.add_argument('--growth-files',type=int,default=80,help='growth file count; Windows seeds may require more')
    parser.add_argument('--windows-disk',type=Path,
                        help='read-only source of a Windows-created GPT data disk; each device gets its own copy')
    parser.add_argument('--boot-image', type=Path, default=ROOT/'XJ380.img', help='read-only source copied into the test directory')
    options = parser.parse_args()
    if not 1<=options.growth_files<=1000:parser.error('--growth-files must be 1..1000')
    if options.windows_terminal_forget:options.windows_recovery=True
    if options.windows_recovery: options.metadata_recovery = True
    if options.metadata_recovery or options.mft_growth: options.metadata_write = True
    if options.metadata_write: options.experimental_write = True
    if options.windows_disk:
        if not options.metadata_write or options.metadata_recovery or options.attribute_list or options.sector_size!=512:
            parser.error('--windows-disk requires --metadata-write, 512-byte sectors and unmodified Windows metadata')
        options.windows_disk=options.windows_disk.resolve(strict=True)
        windows_partition(options.windows_disk)
        windows_source_hash=sha(options.windows_disk)
        if options.mft_growth:
            at,size=windows_partition(options.windows_disk)
            with options.windows_disk.open('rb') as source:
                source.seek(at);data=source.read(size)
            _,mft=record(data,0)
            value=next(a for _,a in attributes(mft) if int.from_bytes(a[:4],'little')==0x80)
            initialized=int.from_bytes(value[56:64],'little')//record_size(data)
            options.growth_files=max(options.growth_files,initialized+16)
            del data
            if options.growth_files>1000:parser.error('Windows seed MFT exceeds the bounded growth probe')
    if options.sector_size==4096 and options.experimental_write and not options.metadata_write:
        parser.error('the legacy overwrite probe uses --sector-size 512; use --metadata-write for 4Kn')
    marker = 'NTFS_P3' if options.experimental_write else 'NTFS_P2'
    for tool in ("qemu-system-x86_64", "mkntfs", "ntfscp", "sgdisk", "mcopy", "debugfs"):
        if not shutil.which(tool):
            raise SystemExit("missing separate host tool: " + tool)
    work = Path(tempfile.mkdtemp(prefix="xj380-ntfs-qemu-"))
    print("NTFS QEMU artifacts:", work, flush=True)
    if options.mft_growth:print('NTFS QEMU growth files:',options.growth_files,flush=True)
    with (work / "build.log").open("w") as output:
        run(ROOT / "ninja", "-f", "build.ninja", "out/kernel.krl", "-j8", cwd=ROOT,
            stdout=output, stderr=subprocess.STDOUT)
    compile_command = ninja_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/ntfs_kernel_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    if options.experimental_write:
        compile_command.append('-DNTFS_P3_WRITE_PROBE=1')
    if options.metadata_write or options.sector_size==4096 or options.attribute_list:
        compile_command.append('-DNTFS_P3_METADATA_PROBE=1')
    if options.sector_size==4096:
        compile_command.append('-DNTFS_P3_4KN_PROBE=1')
    if options.metadata_recovery:
        compile_command.append('-DNTFS_P3_RECOVERY_PROBE=1')
    if options.windows_recovery:
        compile_command.append('-DNTFS_P3_WINDOWS_RECOVERY_PROBE=1')
    if options.windows_terminal_forget:
        compile_command.append('-DNTFS_P3_TERMINAL_FORGET_PROBE=1')
    if options.mft_growth:
        compile_command.append('-DNTFS_P3_MFT_GROWTH_PROBE=1')
        compile_command.append('-DNTFS_P3_GROWTH_FILES='+str(options.growth_files))
    run(*compile_command, cwd=ROOT)
    link_command = ninja_command("out/kernel.krl")
    link_command[link_command.index("-o") + 1] = str(work / "kernel.krl")
    run(*link_command, "--wrap=_Z10mount_rootv", "--wrap=_Z9vfs_writeP8vfs_nodePvmm",
        "--wrap=_Z9vfs_ioctlP8vfs_nodemPv", work / "probe.o", cwd=ROOT)
    boot = work / "boot.img"
    run("cp", "--reflink=auto", "--sparse=always", options.boot_image, boot)
    boot_kernel(boot, work, work / "kernel.krl")
    if options.windows_disk:
        disks=[work/(name+'.img') for name in ('ahci','nvme')]
        for disk in disks:
            # DrvFS sendfile can fail with ENOMEM across the WSL boundary.
            with options.windows_disk.open('rb') as source,disk.open('xb') as destination:
                shutil.copyfileobj(source,destination,1024*1024)
        bounds=[windows_partition(disk) for disk in disks]
    else:
        disks = fixture(work, options.experimental_write, options.metadata_write, options.metadata_recovery,
                        options.windows_recovery,options.sector_size,options.attribute_list,options.windows_terminal_forget)
        bounds=[(1024*1024,62*1024*1024)]*len(disks)
    def mft_size(data):
        _,mft=record(data,0)
        a=next(a for _,a in attributes(mft) if int.from_bytes(a[:4],'little')==0x80)
        return int.from_bytes(a[56:64],'little')
    original_mft_sizes=[mft_size(disk.read_bytes()[at:at+size]) for disk,(at,size) in zip(disks,bounds)] if options.mft_growth else []
    before = [sha(disk) for disk in disks]
    expected = before
    partition_edges = [(disk.read_bytes()[:at], disk.read_bytes()[at+size:]) for disk,(at,size) in zip(disks,bounds)]
    if options.experimental_write and not options.metadata_write:
        expected = []
        original_file = bytes((i * 79 + 17) % 256 for i in range(12000))
        for number, disk in enumerate(disks):
            data = bytearray(disk.read_bytes())
            if number == 0:
                start = data.find(original_file, 1024*1024)
                assert start >= 0 and data.find(original_file, start+1) == -1, 'fixture data must be unique/contiguous'
                data[start+4090:start+4120] = b'\xb6'*30
            else:
                for offset in range(4090, 4120):
                    cluster = 30 if offset < 4096 else 28
                    data[1024*1024 + cluster*4096 + offset%4096] = 0xb6
            expected.append(hashlib.sha256(data).hexdigest())
    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "4096", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
               "-serial", "file:" + str(serial), "-no-reboot", "-no-shutdown",
               "-drive", f"if=none,id=boot,format=raw,file={boot}", "-device", "ahci,id=ahci",
               "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
               "-drive", f"if=none,id=data,format=raw,file={disks[0]}",
               "-device", "ide-hd,bus=ahci.1,drive=data,logical_block_size=512,physical_block_size=512",
               "-drive", f"if=none,id=nvmedata,format=raw,file={disks[1]}",
               "-device", f"nvme,drive=nvmedata,serial=NTFSP2,logical_block_size={options.sector_size},physical_block_size={options.sector_size},discard_granularity={options.sector_size}",
               "-netdev", "user,id=net0", "-device", "e1000,netdev=net0",
               "-audiodev", "driver=none,id=snd0", "-device", "ich9-intel-hda",
               "-device", "hda-output,audiodev=snd0"]
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   cwd=ROOT, env={**os.environ, "TMPDIR": str(work)}, text=True)
        try:
            timeout=max(600,options.growth_files*3) if options.mft_growth else 180
            started=time.monotonic();deadline=started+timeout
            entered = False
            while time.monotonic() < deadline and process.poll() is None:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                if any(token in content for token in ('NTFS_P2 FAIL', 'NTFS_P2 DONE FAIL', 'NTFS_P3 FAIL', 'NTFS_P3 DONE FAIL')):
                    raise AssertionError(content[-14000:])
                if marker + " DONE PASS" in content:
                    print("\n".join(line for line in content.splitlines() if "NTFS_P2" in line or "NTFS_P3" in line), flush=True)
                    break
                if not entered and time.monotonic() > started+10:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                time.sleep(0.1)
            else:
                raise AssertionError("NTFS probe did not finish; see " + str(serial) + "\n" +
                                     (work/'qemu.log').read_text(errors='replace')[-2000:])
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
    if options.metadata_write:
        for number,(disk, (head, tail),(at,size)) in enumerate(zip(disks, partition_edges,bounds)):
            current = disk.read_bytes()
            assert current[:at] == head and current[at+size:] == tail, 'partition metadata changed'
            partition = work/(disk.stem+'-metadata-readback.img')
            partition.write_bytes(current[at:at+size])
            expected_file = bytes((i*79+17)%256 for i in range(17)) + bytes(9000-17)
            assert subprocess.check_output(['ntfscat',str(partition),'/Renamed-中文.bin']) == expected_file
            assert subprocess.check_output(['ntfscat',str(partition),'/resident.txt']) == b'\xb6'*30
            for removed in ('/new.txt','/newdir'):
                result = subprocess.run(['ntfscat',str(partition),removed],capture_output=True)
                assert result.returncode != 0, removed
            if options.metadata_recovery and not options.windows_recovery:
                assert subprocess.check_output(['ntfscat',str(partition),'/recovered.txt']) == b''
            if options.mft_growth:
                actual_size=mft_size(partition.read_bytes())
                assert actual_size>original_mft_sizes[number],(actual_size,original_mft_sizes[number])
                last=options.growth_files-1
                assert subprocess.check_output(['ntfscat',str(partition),f'/growth-{last//40}/entry-{last:03d}'])==b''
        print('AHCI/NVMe native metadata transactions: independent readback and partition guards PASS',flush=True)
        if options.windows_disk:assert sha(options.windows_disk)==windows_source_hash,'source Windows disk changed'
        return
    assert [sha(disk) for disk in disks] == expected, "unexpected NTFS data/metadata/partition changes"
    if options.experimental_write:
        print("AHCI/NVMe: exact expected data changes; all metadata and partition bytes unchanged.", flush=True)
        with disks[0].open('rb') as source, (work/'ahci-readback.img').open('wb') as target:
            source.seek(1024*1024)
            target.write(source.read(62*1024*1024))
        if shutil.which('ntfscat'):
            actual = subprocess.check_output(['ntfscat', str(work/'ahci-readback.img'), '/nonresident.bin'])
            assert actual == original_file[:4090] + b'\xb6'*30 + original_file[4120:]
            print('Independent ntfscat readback: PASS', flush=True)
    else:
        print("AHCI/NVMe: zero write/flush requests; complete data-disk hashes unchanged.", flush=True)


if __name__ == "__main__":
    main()
