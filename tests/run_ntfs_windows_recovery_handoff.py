#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Hand an interrupted native recovery of a real Windows log back to Windows.

Uses only new copies of an owned crash case. Windows media, the crash source,
and the successful Windows recovery oracle stay readonly. Production hosted
binaries must already have been built by run_ntfs_windows_acceptance.py.
"""
import argparse
import json
import mmap
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from ntfs_metadata_fixture import attributes, record, record_size, runs
from ntfs_windows_image import copy_exact, extract, native_manifest, replace, windows_manifest
from run_ntfs_windows import ROOT, save, sha


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ('media','work','native-work'):
        parser.add_argument('--'+name,type=Path,required=True)
    parser.add_argument('--crash-case',type=Path)
    parser.add_argument('--oracle-case',type=Path)
    parser.add_argument('--seed-case',type=Path,help='instead cut MFT mirror/primary writes during native MFT growth')
    parser.add_argument('--vnc-port',type=int,default=5960)
    args=parser.parse_args();assert not (ROOT/'.dontclean').exists()
    work=args.work.resolve();assert not work.exists();work.mkdir(parents=True)
    media=args.media.resolve(strict=True);native=args.native_work.resolve(strict=True)
    assert bool(args.seed_case)!=bool(args.crash_case), 'choose a Windows seed or a crash case'
    crash=(args.seed_case or args.crash_case).resolve(strict=True)
    source=crash/'disk.img';token=json.loads((crash/'input.json').read_text())['nonce']
    evidence=json.loads((crash/'result.json').read_text())
    assert evidence['passed']
    expected=None
    if args.seed_case:
        assert evidence['phase']=='seed' and evidence['termination']=='Windows-wpeutil-shutdown'
    else:
        assert evidence['termination']=='host-hard-stop-during-Windows-metadata-workload'
        assert args.oracle_case is not None
        oracle=args.oracle_case.resolve(strict=True)
        oracle_evidence=json.loads((oracle/'result.json').read_text())
        assert oracle_evidence['passed'] and oracle_evidence['phase']=='manifest'
        expected=windows_manifest(oracle_evidence)
    binaries={name:native/name for name in ('native','reader','matrix')}
    inputs=[source,media,*binaries.values()]
    assert all(path.is_file() and not path.is_symlink() for path in inputs)
    assert source.stat().st_size==128*1024*1024 and media.suffix.lower()=='.iso'
    hashes={str(path):sha(path) for path in inputs}
    result={'passed':False,'implementation_sha256':json.loads(
            (ROOT/'OpenXJ380/driver/fs/ntfs/SOURCE.json').read_text())['sources'],'inputs':hashes,'checks':{}}
    # Native stdio/ASan image workloads run on Linux storage. DrvFS can reject
    # their large libc reads even when ordinary small transfers succeed.
    local=Path(tempfile.mkdtemp(prefix='xj380-ntfs-windows-handoff-'))
    result['local_artifacts']=str(local)
    environment={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1:quarantine_size_mb=16',
                 'UBSAN_OPTIONS':'halt_on_error=1:print_stacktrace=1'}

    def command(label,invocation):
        print('Recovery handoff:',label,flush=True)
        with (work/(label+'.log')).open('xb') as output:
            subprocess.run([str(value) for value in invocation],cwd=ROOT,env=environment,
                           stdout=output,stderr=subprocess.STDOUT,check=True)
        return (work/(label+'.log')).read_text(errors='replace')

    def clone(original,destination):
        with original.open('rb') as reader,destination.open('xb') as writer:
            copy_exact(reader,writer,original.stat().st_size)

    try:
        command('source-policy',[sys.executable,ROOT/'OpenXJ380/tools/check_ntfs_sources.py'])
        dirty=local/'source-volume.img';extract(source,dirty)
        baseline=local/'native-recovery-baseline.img';clone(dirty,baseline)
        with dirty.open('rb') as stream,mmap.mmap(stream.fileno(),0,access=mmap.ACCESS_READ) as data:
            _,mft=record(data,0)
            mft_attribute=next(value for _,value in attributes(mft) if int.from_bytes(value[:4],'little')==0x80)
            initial_mft=int.from_bytes(mft_attribute[56:64],'little');record_bytes=record_size(data)
            mft_at=int.from_bytes(data[48:56],'little')*4096
            mirror_at=int.from_bytes(data[56:64],'little')*4096
        count=initial_mft//record_bytes+16
        assert not args.seed_case or count<=1000, 'bounded MFT growth probe'
        operation='fill:'+str(count) if args.seed_case else 'recover'
        result['operation']=operation
        trace=[json.loads(line) for line in command('recovery-trace',[
               binaries['matrix'],baseline,operation,'trace']).splitlines()]
        assert trace[0]['open']==0 and trace[0]['result']==0
        if expected is not None:
            assert native_manifest(binaries['native'],binaries['reader'],baseline)==expected
        with dirty.open('rb') as stream,mmap.mmap(stream.fileno(),0,access=mmap.ACCESS_READ) as data:
            _,log_record=record(data,2)
            log_attribute=next(value for _,value in attributes(log_record)
                               if int.from_bytes(value[:4],'little')==0x80)
            mapping=list(runs(log_attribute))
        extents=[(lcn*4096,(lcn+count)*4096) for _,lcn,count in mapping]
        restarts=[lcn*4096+(page-vcn)*4096 for page in (0,1)
                  for vcn,lcn,count in mapping if vcn<=page<vcn+count]
        io=trace[1:]
        first_home=next(index for index,event in enumerate(io) if event['event']=='write' and
                        not any(begin<=event['offset'] and event['offset']+event['length']<=end
                                for begin,end in extents))
        restart_writes=[index for index in range(first_home) if io[index]['event']=='write' and
                        io[index]['offset'] in restarts][-2:]
        assert len(restart_writes)==2
        published=next(index for index in range(restart_writes[-1]+1,first_home) if io[index]['event']=='flush')
        if args.seed_case:
            mirror=next(index for index,event in enumerate(io) if event['event']=='write' and
                        event['offset']==mirror_at and event['length']==record_bytes)
            primary=next(index for index in range(mirror+1,len(io)) if io[index]['event']=='write' and
                         io[index]['offset']==mft_at and io[index]['length']==record_bytes)
            cases=[('torn-growth-mft-mirror',mirror),('torn-growth-mft-primary',primary)]
        else:cases=[('sealed-recovery-before-homes',published),('torn-recovery-home',first_home)]
        save(work/'boundaries.json',{'io':io,'cases':{name:io[index] for name,index in cases}})
        for name,index in cases:
            event=io[index];volume=local/(name+'-volume.img');clone(dirty,volume)
            status=json.loads(command(name+'-cut',[binaries['matrix'],volume,operation,
                              event['event']+':'+str(event['ordinal']),'persist']))
            assert status.get('result',status['open'])==-5 and status['failed'],status
            if args.seed_case:
                recovered=local/(name+'-native-expected.img');clone(volume,recovered)
                command(name+'-native-recovery',[binaries['native'],recovered,'recover'])
                expected=native_manifest(binaries['native'],binaries['reader'],recovered)
                with recovered.open('rb') as stream,mmap.mmap(stream.fileno(),0,access=mmap.ACCESS_READ) as data:
                    _,mft=record(data,0)
                    value=next(a for _,a in attributes(mft) if int.from_bytes(a[:4],'little')==0x80)
                    assert int.from_bytes(value[56:64],'little')>initial_mft, 'cut must commit actual MFT growth'
            disk=work/(name+'-disk.img');replace(source,volume,disk)
            case=work/name
            command(name,[sys.executable,ROOT/'tests/run_ntfs_windows.py','--media',media,'--work',case,
                          '--phase','manifest','--backend','vmware','--source',disk,'--nonce',token,
                          '--vnc-port',args.vnc_port])
            checked=json.loads((case/'result.json').read_text());assert checked['passed']
            actual=windows_manifest(checked)
            save(work/(name+'-comparison.json'),{'expected':expected,'windows':actual})
            assert actual==expected,'Windows recovery must retain the complete expected namespace and content'
            returned=local/(name+'-Windows-return.img');extract(case/'disk.img',returned)
            assert native_manifest(binaries['native'],binaries['reader'],returned)==expected
            result['checks'][name]={'passed':True,'entries':len(actual),'cut':event}
        result['passed']=True
    except Exception as error:
        result['failure']=str(error)
        raise
    finally:
        result['sources_unchanged']=all(sha(Path(path))==value for path,value in hashes.items())
        result['passed']=result['passed'] and result['sources_unchanged']
        save(work/'acceptance.json',result)
        assert result['sources_unchanged'],'an input changed'
    print('Windows interrupted-recovery handoff PASS:',work/'acceptance.json',flush=True)


if __name__=='__main__':main()
