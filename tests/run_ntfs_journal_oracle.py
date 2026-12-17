#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare native recovery with the pinned MIT DiscUtils journal replayer.

Fetches only explicitly reviewed MIT files, retaining their original headers.
Needs .NET SDK 10 and separate mkntfs/ntfscp host tools. All images are disposable.
No upstream C# file is linked into the OS or copied into the source tree.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import urllib.request
from ntfs_metadata_fixture import unpack, mft_mapping, attribute_fragments, assembled
from ntfs_mft_fixture import attribute_list_mft
from ntfs_windows_log_fixture import windows_log

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT/'OpenXJ380/driver/fs/ntfs'


def run(*args, **options):
    return subprocess.run([str(a) for a in args],check=True,**options)


def windows_path(path):
    return subprocess.check_output(['wslpath','-w',str(path.resolve())],text=True).strip()


def normalized(data):
    result = bytearray(data)
    at = 0
    while at < len(result):
        signature = result[at:at+4]
        size = int.from_bytes(result[at+28:at+32],'little') if signature==b'FILE' else 4096 if signature==b'INDX' else 0
        if size not in (1024,4096):size=0
        if size and at+size <= len(result):
            logical = unpack(result[at:at+size])
            offset = int.from_bytes(logical[4:6],'little')
            count = int.from_bytes(logical[6:8],'little')
            logical[offset:offset+count*2] = bytes(count*2)
            result[at:at+size] = logical
            at += size
        else: at += 1024
    return bytes(result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work',type=Path,default=ROOT/'out/tests/ntfs-journal-oracle')
    parser.add_argument('--operations',nargs='+',default=['create','mkdir','grow','shrink','pwrite','rename','unlink'])
    parser.add_argument('--sector-size',type=int,choices=(512,4096),default=512)
    parser.add_argument('--attribute-list',action='store_true')
    parser.add_argument('--mft-growth',action='store_true',help='exhaust initialized MFT space before snapshot operations')
    parser.add_argument('--windows-recovery',action='store_true',help='also compare constructed foreign redo/undo logs')
    args = parser.parse_args()
    work = args.work.resolve();work.mkdir(parents=True,exist_ok=True)
    reference = json.loads((CORE/'REFERENCES.json').read_text())['permissive_implementation_references'][0]
    for name, expected in reference['reviewed_files'].items():
        if '/Journal/' not in name or name.endswith('NtfsHibernation.cs'): continue
        target = work/Path(name).name
        if not target.exists() or hashlib.sha256(target.read_bytes()).hexdigest() != expected:
            url = f"https://raw.githubusercontent.com/LTRData/DiscUtils/{reference['commit']}/{name}"
            target.write_bytes(urllib.request.urlopen(url,timeout=30).read())
        assert hashlib.sha256(target.read_bytes()).hexdigest() == expected, name
        assert 'Copyright (c) 2026, DiscUtils contributors' in target.read_text()[:200]
    for name in ('DISCUTILS_LICENSE.txt','DISCUTILS_NOTICE.txt'): shutil.copyfile(CORE/name,work/name)
    for source in (ROOT/'tests/ntfs_journal_oracle').glob('*.cs'): shutil.copyfile(source,work/source.name)
    project = work/'Oracle.csproj'
    project.write_text('<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType>'
                       '<TargetFramework>net10.0</TargetFramework><ImplicitUsings>enable</ImplicitUsings>'
                       '<Nullable>disable</Nullable></PropertyGroup></Project>\n')
    dotnet = shutil.which('dotnet') or shutil.which('dotnet.exe')
    if not dotnet: raise SystemExit('missing .NET SDK 10')
    convert = windows_path if dotnet.endswith('.exe') else str
    run(dotnet,'build',convert(project),'--nologo','--ignore-failed-sources','-v:q')
    binary = work/'native-metadata'
    run('g++','-std=c++17','-O2','-I',CORE,
        *(CORE/name for name in ('native.cpp','names.cpp','journal.cpp','write.cpp','recovery.cpp','recovery_actions.cpp')),
        ROOT/'tests/native_ntfs_metadata_harness.cpp','-o',binary)
    base = work/'oracle-base.img'
    with base.open('wb') as image: image.truncate(16*1024*1024)
    run('mkntfs','-F','-Q','-s',args.sector_size,'-c',4096,base,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    source = work/'oracle-data';source.write_bytes(bytes(i%251 for i in range(12000)))
    run('ntfscp',base,source,'/data.bin',stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    if args.windows_recovery:
        source.write_bytes(b'0123456789abcdef')
        run('ntfscp',base,source,'/small.txt',stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        source.write_bytes(bytes(i%251 for i in range(12000)))
    if args.attribute_list:
        base.write_bytes(attribute_list_mft(base.read_bytes(),nonresident_list=True,bitmap_resident=True,
                                            full_extensions=True,full_base=True))
    if args.mft_growth:
        def state():
            data=base.read_bytes();size,root,first,mapping=mft_mapping(data)
            bits=assembled(data,attribute_fragments(data,0,0xb0))
            initialized=int.from_bytes(first[56:64],'little');allocated=int.from_bytes(first[40:48],'little')
            free=[n for n in range(24,initialized//size) if not bits[n//8] & (1 << (n%8))]
            return initialized,allocated,free
        free=len(state()[2]);n=next(n for n in range(1,150) if n+(n+59)//60==free)
        result=json.loads(subprocess.check_output([str(binary),str(base),'fill:'+str(n)]))
        assert result['result']==0,result
        i=0
        while True:
            initialized,allocated,free=state()
            if initialized==allocated and not free:break
            result=json.loads(subprocess.check_output([str(binary),str(base),'create:reserve-'+str(i)]))
            assert result['result']==0,result
            i+=1;assert i<30
    for operation in args.operations:
        directory = work/operation;directory.mkdir(exist_ok=True)
        baseline = directory/'baseline.img';shutil.copyfile(base,baseline)
        status = json.loads(subprocess.check_output([str(binary),str(baseline),operation]))
        assert status['open']==0 and status['result']==0,status
        dirty = directory/'dirty.img';shutil.copyfile(base,dirty)
        status = json.loads(subprocess.check_output([str(binary),str(dirty),operation,
                                                    f"flush:{status['flushes']-3}",'persist']))
        assert status['result']==-5,status
        native = directory/'native.img';oracle = directory/'oracle.img'
        shutil.copyfile(dirty,native);shutil.copyfile(dirty,oracle)
        pages = directory/'clusters'
        if pages.exists(): shutil.rmtree(pages)
        run(dotnet,convert(work/'bin/Debug/net10.0/Oracle.dll'),convert(oracle),convert(pages))
        status = json.loads(subprocess.check_output([str(binary),str(native),'recover']))
        assert status['open']==0,status
        with native.open('rb') as image:
            for page in pages.glob('*.bin'):
                image.seek(int(page.stem)*4096)
                assert normalized(image.read(4096)) == normalized(page.read_bytes()), (operation,page.name)
        if operation in ('grow','shrink','pwrite','rename','create'):
            path = '/Renamed-中文.bin' if operation=='rename' else '/new.txt' if operation=='create' else '/data.bin'
            actual = subprocess.check_output(['ntfscat',str(oracle),path])
            expected = subprocess.check_output(['ntfscat',str(native),path])
            assert actual == expected,operation
        print(operation+': independent native-log parsing, replay and logical home images PASS',flush=True)
    if args.windows_recovery:
        original=base.read_bytes()
        for version in (1,2):
            for outcome in ('committed','forgotten','active','clr'):
                directory=work/f'windows-{version}-{outcome}';directory.mkdir(exist_ok=True)
                data,expected=windows_log(original,version=version,outcome=outcome,tables=True,wrap=True,tail=True)
                native=directory/'native.img';oracle=directory/'oracle.img'
                native.write_bytes(data);oracle.write_bytes(data)
                pages=directory/'clusters'
                if pages.exists():shutil.rmtree(pages)
                # The reference writes only this disposable clone. Its undo
                # output is an in-memory-result oracle, not a persistent WAL.
                run(dotnet,convert(work/'bin/Debug/net10.0/Oracle.dll'),convert(oracle),convert(pages),'allow-undo')
                status=json.loads(subprocess.check_output([str(binary),str(native),'recover']))
                assert status['open']==0,status
                with native.open('rb') as image:
                    for page in pages.glob('*.bin'):
                        image.seek(int(page.stem)*4096)
                        assert normalized(image.read(4096))==normalized(page.read_bytes()),(version,outcome,page.name)
                assert subprocess.check_output(['ntfscat',str(native),'/small.txt'])==expected
                assert subprocess.check_output(['ntfscat',str(oracle),'/small.txt'])==expected
                print(f'Windows-layout LFS {version}, {outcome}: independent overlay result PASS',flush=True)


if __name__=='__main__': main()
