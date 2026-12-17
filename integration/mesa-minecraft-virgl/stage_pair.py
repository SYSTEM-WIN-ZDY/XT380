# SPDX-License-Identifier: Apache-2.0
from pathlib import Path
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile

root = Path(os.environ.get('XJ380_PAIR_PROJECT', '/mnt/c/xj380/xj380')).resolve()
storage = Path(os.environ['XJ380_PAIR_WORKTREE']).resolve() / 'out'
case = Path(__file__).resolve().parent
tree = case/'tree'
exchange = root/'out/gpu-merge-coordination-20261204'
input_image = root/'out/minecraft/qemu-tcg-20261201/prepared.img'
input_world = exchange/'runtime-test/demo-world.tar.zst'
input_options = root/'out/minecraft/client-guest-20261124/saved-world14/options.txt'
timeout_seconds = 1800
heap_mib = 1024
save_root = '/minecraft-acceptance/game/saves/Demo_World'

def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f,'sha256').hexdigest()

def put(path, obj):
    path.write_text(json.dumps(obj,indent=2)+'\n')

def entire_disk(path_in,path_out):
    with path_in.open('rb') as incoming, path_out.open('xb') as outgoing:
        shutil.copyfileobj(incoming,outgoing,1 << 20)

def layout(disk):
    with disk.open('rb') as f:
        f.seek(512)
        gpt=f.read(512)
        assert gpt[:8]==b'EFI PART'
        table,count,size=struct.unpack_from('<QII',gpt,72)
        assert size>=128 and count<=1024
        f.seek(table*512)
        entries=[f.read(size) for _ in range(count)]
    regions={}
    types={'af3dc60f838472478e793d69d8477de4':'root','28732ac11ff8d211ba4b00a0c93ec93b':'esp'}
    for e in entries:
        if e[:16].hex() in types:
            name=types[e[:16].hex()]
            first,last=struct.unpack_from('<QQ',e,32)
            assert first<last and (last+1)*512<=disk.stat().st_size and name not in regions
            regions[name]=(first*512,(last-first+1)*512)
    assert set(regions)=={'root','esp'}
    return regions

def unpack(disk, path, region):
    offset,count=region
    with disk.open('rb') as src,path.open('xb') as dst:
        src.seek(offset)
        while count:
            data=src.read(min(count,1<<20))
            assert data
            if data.count(0)==len(data):
                dst.seek(len(data),1)
            else:
                dst.write(data)
            count-=len(data)
        dst.truncate(region[1])

def pack(disk, path, region):
    offset,count=region
    assert path.stat().st_size==count
    # Copy zeroed ext4 ranges too. The original raw disk can contain bytes
    # there, and a zero range can belong to real allocated file blocks.
    with path.open('rb') as src,disk.open('r+b') as dst:
        dst.seek(offset)
        shutil.copyfileobj(src,dst,1<<20)

def debug(ext,command,write=False):
    return subprocess.run(['debugfs',*(['-w'] if write else []),'-R',command,ext],
                          capture_output=True,check=True)

def replace(ext, guest, host):
    debug(ext,f'rm {guest}',True)
    command=debug(ext,f'write {host} {guest}',True)
    expected=host.read_bytes()
    assert debug(ext,f'cat {guest}').stdout==expected, (guest,command.stderr.decode(errors='replace'))

def fsck(ext, path):
    with path.open('w') as log:
        subprocess.run(['e2fsck','-fn',ext],stdout=log,stderr=subprocess.STDOUT,check=True)

def sync_esp(disk,kernel,offset):
    spec=importlib.util.spec_from_file_location('pair_disk_format',root/'OpenXJ380/tools/make_disk_image.py')
    module=importlib.util.module_from_spec(spec)
    sys.modules[spec.name]=module
    spec.loader.exec_module(module)
    volume=f'{disk}@@{offset}'
    descriptor=f'::/{module.ROOT_BINDING_PATH}'
    old=case/'prior-root.bin'
    subprocess.run(['mcopy','-o','-i',volume,descriptor,old],check=True)
    binding=module.parse_root_binding(old.read_bytes())
    assert binding['filesystem']=='ext4'
    size,crc=module.file_fingerprint(kernel)
    new=case/'matching-root.bin'
    new.write_bytes(module.root_binding(*(binding[n] for n in ('disk_guid','root_guid','esp_guid','filesystem_uuid')),
                                        size,crc))
    check=case/'esp-readback'
    guest_kernel='::/system/kernel.krl'
    for payload,destination in ((kernel,guest_kernel),(new,descriptor)):
        subprocess.run(['mcopy','-o','-i',volume,payload,destination],check=True)
        subprocess.run(['mcopy','-o','-i',volume,destination,check],check=True)
        assert check.read_bytes()==payload.read_bytes()
    check.unlink()
    subprocess.run(['mcopy','-o','-i',volume,'::/EFI/BOOT/BOOTX64.EFI',case/'stage-bootx64.efi'],check=True)
    return {'crc32c':hex(crc),'size':size,'binding_sha256':digest(new)}

def compile_coordinator():
    runtime=tree/'out/xapi'
    objs=sorted(p for p in runtime.rglob('*.o') if
                p.name not in ('constart.cpp.o','xaudio_player.cpp.o','xmp3.cpp.o','xtls.cpp.o') and
                'network' not in p.parts)
    libs=[runtime/name for name in ('libxnet.a','libxmedia.a','liballoc-x86_64.a')]
    assert objs and all(p.is_file() for p in libs)
    source=tree/'tests/minecraft_client_coordinator.cpp'
    obj=case/'game-coordinator.o'
    elf=case/'game-coordinator.elf'
    subprocess.run(['g++','-std=c++11','-O2','-Wall','-Wextra','-Werror','-ffreestanding',
                    '-fno-builtin','-fno-exceptions','-fno-stack-protector','-nostdinc',
                    '-I',tree/'user/xapi/include','-I',tree/'include',
                    f'-DXJ380_MINECRAFT_CLIENT_TIMEOUT_SECONDS={timeout_seconds}',
                    f'-DXJ380_MINECRAFT_CLIENT_HEAP_MIB={heap_mib}','-c',source,'-o',obj],check=True)
    subprocess.run(['ld','-Ttext=0x200000','--start-group',*objs,*libs,
                    obj,'--end-group','-o',elf],check=True)
    return elf,{str(item.relative_to(tree)):digest(item) for item in [*objs,*libs,source]}

def prepare_common():
    authorized=json.loads((case/'owner.json').read_text())
    assert authorized['case']==str(case) and authorized['purpose']=='Matched Minecraft VirGL capture-view trial'
    storage.mkdir(exist_ok=True)
    assert not storage.is_symlink()
    assert shutil.disk_usage(storage).free >= 8<<30 and shutil.disk_usage(case).free >= 3<<30
    assert not (case/'volumes.json').exists()
    known={
        input_image:'5da8ce44edccf7d4c83a8f818cf7f5027ad271ab76ebf6216890a626cf9a45db',
        input_world:'b636d5f8988df3d1f5aa6d583908a2449c3370efa75f6394539710668897981f',
        input_options:'fbd29e11ee1e15a5644d75f88aa7c39c02d9ddddc59ef0a34f324a652c67ff57'}
    for path,value in known.items():
        assert digest(path)==value,path
    directory=Path(tempfile.mkdtemp(prefix='xj380-mesa-game-view-',dir=storage))
    put(case/'volumes.json',{'owner':str(case),'images':str(directory)})
    base=directory/'common.img'
    entire_disk(input_image,base)
    regions=layout(base)
    ext=case/'staging-root.ext4'
    unpack(base,ext,regions['root'])

    elf,compile_inputs=compile_coordinator()
    (case/'backend.conf').write_text('auto\n')
    common_files={
        '/system/kernel.krl':tree/'out/kernel.krl',
        '/system/mod/graphics.sys':case/'reference-graphics.sys',
        '/apps/system/login/login.elf':elf,
        '/apps/system/x11/x11.elf':tree/'out/x11.elf',
        '/apps/system/wayland/wayland.elf':tree/'out/wayland.elf',
        '/apps/system/linux-gui/linux-gui.elf':tree/'out/linux-gui.elf',
        '/config/graphics/backend.conf':case/'backend.conf',
        '/minecraft-acceptance/game/options.txt':input_options,
    }
    for dir_name in ('/config/graphics','/minecraft-acceptance/game','/minecraft-acceptance/game/saves',save_root):
        debug(ext,f'mkdir {dir_name}',True)
    for guest,host in common_files.items():
        replace(ext,guest,host)
    source_tar=case/'source-world.tar'
    with source_tar.open('xb') as output:
        subprocess.run(['zstd','-q','-d','-c',input_world],stdout=output,check=True)
    with tarfile.open(source_tar) as tar:
        for member in tar:
            path=Path(member.name)
            assert path.parts[0]=='Demo_World' and all(part!='..' for part in path.parts)
            assert member.isdir() or member.isfile()
        tar.extractall(case,filter='data')
    source_tar.unlink()
    prior=case/'prior-world'
    prior.mkdir()
    debug(ext,f'rdump {save_root} {prior}')
    previous=prior/'Demo_World'
    for file in sorted(previous.rglob('*')):
        if file.is_file():
            debug(ext,f'rm {save_root}/{file.relative_to(previous)}',True)
    world={}
    source=case/'Demo_World'
    for item in sorted(source.rglob('*')):
        relative = item.relative_to(source)
        # This runtime lock is recreated when the game opens the staged world.
        if relative == Path('session.lock'):
            continue
        guest=f'{save_root}/{relative}'
        if item.is_dir():
            debug(ext,f'mkdir {guest}',True)
        else:
            replace(ext,guest,item)
            world[guest]=digest(item)
    assert len(world)==23,len(world)
    fsck(ext,case/'initial-root-fsck.log')
    pack(base,ext,regions['root'])
    ext.unlink()
    shutil.rmtree(prior)
    boot=sync_esp(base,tree/'out/kernel.krl',regions['esp'][0])
    common_files['/EFI/BOOT/BOOTX64.EFI']=case/'stage-bootx64.efi'
    identity={guest[1:]:digest(host) for guest,host in common_files.items()}
    paired={name:digest(case/(name+'-graphics.sys')) for name in ('reference','candidate')}
    assert paired['reference']!=paired['candidate']
    put(case/'common.json',{'base_image_sha256':digest(base),'inputs':{str(k):v for k,v in known.items()},
        'boot_binding':boot,'files':identity,'world':world,'compile_inputs':compile_inputs,
        'modules':paired,'timeout_seconds':timeout_seconds,'heap_mib':heap_mib})
    print('Common image assembled and checked.',flush=True)

def prepare_arm(arm):
    assert arm in ('reference','candidate')
    metadata=json.loads((case/'common.json').read_text())
    directory=Path(json.loads((case/'volumes.json').read_text())['images'])
    assert directory.parent==storage and directory.name.startswith('xj380-mesa-game-view-')
    base=directory/'common.img'
    assert digest(base)==metadata['base_image_sha256']
    work=case/arm
    work.mkdir()
    (work/'source').mkdir()
    disk=directory/(arm+'.img')
    entire_disk(base,disk)
    identity=metadata['files'].copy()
    if arm=='candidate':
        ext=case/'staging-root.ext4'
        region=layout(disk)['root']
        unpack(disk,ext,region)
        replace(ext,'/system/mod/graphics.sys',case/'candidate-graphics.sys')
        fsck(ext,work/'prepared-fsck.log')
        pack(disk,ext,region)
        ext.unlink()
        identity['system/mod/graphics.sys']=digest(case/'candidate-graphics.sys')
    put(work/'identity.json',identity)
    put(work/'prepared.json',{'project':str(root),'image':str(disk),'image_sha256':digest(disk),
        'image_bytes':disk.stat().st_size,'client_timeout_seconds':timeout_seconds,'client_heap_mib':heap_mib,
        'scope':'dedicated-demo-client','demo':True,'drm_ioctl_trace':False,'variant':arm})
    print(work/'prepared.json',flush=True)

def main():
    assert not os.path.lexists(root/'.dontclean')
    assert not os.path.lexists(storage.parent/'.dontclean')
    if sys.argv[1]=='common':
        prepare_common()
    else:
        prepare_arm(sys.argv[1])

if __name__=='__main__':
    main()
