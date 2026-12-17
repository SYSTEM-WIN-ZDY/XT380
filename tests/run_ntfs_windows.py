#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Real Windows NTFS acceptance in WinPE on one disposable, owned VM disk.

Only the supplied installation ISO is read. No source WIM is modified and no
physical device, original VM, host share or network is exposed to the guest.
The Windows SDK builds a separate original host-test agent, never OS code.
"""
import argparse
import binascii
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import stat
import struct
import subprocess
import time
import uuid
from ntfs_windows_image import partition

ROOT = Path(__file__).resolve().parents[1]
DISK_BYTES = 128 * 1024 * 1024
CONTROL_START, CONTROL_LIMIT, CONTROL_RECORD = 65536, 4 * 1024 * 1024, 16384


def sha(path):
    if re.match(r'^/mnt/[a-z]/',str(path)):
        literal="'"+windows(path).replace("'","''")+"'"
        value=subprocess.check_output(['powershell.exe','-NoProfile','-NonInteractive','-Command',
                                       '(Get-FileHash -LiteralPath '+literal+' -Algorithm SHA256).Hash'],
                                      text=True).strip().lower()
        assert re.fullmatch('[0-9a-f]{64}',value)
        return value
    result = hashlib.sha256()
    try:
        with path.open('rb') as source:
            while block := source.read(1024 * 1024):result.update(block)
        return result.hexdigest()
    except OSError as error:
        if error.errno!=errno.ENOMEM:raise
        literal="'"+windows(path).replace("'","''")+"'"
        value=subprocess.check_output(['powershell.exe','-NoProfile','-NonInteractive','-Command',
                                       '(Get-FileHash -LiteralPath '+literal+' -Algorithm SHA256).Hash'],
                                      text=True).strip().lower()
        assert re.fullmatch('[0-9a-f]{64}',value)
        return value


def windows(path):
    return subprocess.check_output(['wslpath','-w',str(path.resolve())],text=True).strip()


def save(path,value):
    path.write_text(json.dumps(value,indent=2,ensure_ascii=True)+'\n')


def build_agent(work):
    installations=Path('/mnt/c/Program Files/Microsoft Visual Studio')
    scripts=sorted(installations.glob('*/Community/VC/Auxiliary/Build/vcvars64.bat'))
    if not scripts:raise RuntimeError('a licensed Visual Studio x64 C++ toolchain is required')
    command=work/'build-agent.cmd'
    command.write_bytes((
        '@echo off\r\ncall "'+windows(scripts[-1])+'" >nul\r\n'
        'if errorlevel 1 exit /b 1\r\n'
        'cl /nologo /std:c++17 /EHsc /MT /W4 /WX /O2 /utf-8 '
        '/Fo:"'+windows(work/'agent.obj')+'" /Fe:"'+windows(work/'agent.exe')+'" "'+
        windows(ROOT/'tests/ntfs_windows_guest.cpp')+'" bcrypt.lib advapi32.lib\r\n'
        'exit /b %errorlevel%\r\n').encode('utf-8'))
    with (work/'build-agent.log').open('wb') as output:
        subprocess.run(['cmd.exe','/d','/c',windows(command)],stdout=output,stderr=subprocess.STDOUT,check=True)


def payload(work,phase,nonce,growth_files=0,fixture=None):
    folder=work/'payload';folder.mkdir()
    shutil.copyfile(work/'agent.exe',folder/'agent.exe')
    if phase=='trace-manifest':
        assert fixture is not None
        with fixture.open('rb') as source,(folder/'fixture.img').open('xb') as destination:
            shutil.copyfileobj(source,destination,1024*1024)
    diskpart='select disk 0\r\ncreate partition msr size=16 offset=4096\r\ncreate partition primary\r\n'
    diskpart+='format fs=ntfs unit=4096 label=XJNTFSP3 quick\r\nassign letter=R\r\nexit\r\n'
    (folder/'diskpart.txt').write_bytes(diskpart.encode('ascii'))
    script='@echo off\r\nsetlocal\r\n'
    script+='"%~dp0agent.exe" authorize R:\\ '+nonce+'\r\nif errorlevel 1 goto fail\r\n'
    if phase=='trace-manifest':
        script+='"%~dp0agent.exe" trace-install R:\\ '+nonce+' "%~dp0fixture.img"\r\nif errorlevel 1 goto fail\r\n'
    if phase=='seed':
        script+='diskpart /s "%~dp0diskpart.txt" >X:\\xj-diskpart.txt 2>&1\r\n'
        script+='set diskcode=%errorlevel%\r\n"%~dp0agent.exe" log R:\\ '+nonce+' X:\\xj-diskpart.txt\r\n'
        script+='if not "%diskcode%"=="0" goto fail\r\n'
    else:
        script+='"%~dp0agent.exe" assign R:\\ '+nonce+'\r\nif errorlevel 1 goto fail\r\n'
    def check_disk(repair=False):
        command='chkdsk R: /f /x' if repair else 'chkdsk R:'
        gate='if not "%code%"=="0" if not "%code%"=="1" goto fail\r\n' if repair else 'if not "%code%"=="0" goto fail\r\n'
        return (command+' >X:\\xj-chkdsk.txt 2>&1\r\nset code=%errorlevel%\r\n'
                '"%~dp0agent.exe" log R:\\ '+nonce+' X:\\xj-chkdsk.txt\r\n'
                '"%~dp0agent.exe" chkdsk R:\\ '+nonce+' %code%\r\n'+gate)
    if phase in ('native-core','native-vfs'):script+=check_disk()
    if phase=='diagnostic-repair':script+=check_disk(repair=True)
    operation='stress' if phase=='crash' else 'manifest' if phase in ('diagnostic-repair','trace-manifest') else phase
    script+='"%~dp0agent.exe" '+operation+' R:\\ '+nonce+ \
            (' '+str(growth_files) if phase=='native-vfs' else '')+'\r\nif errorlevel 1 goto fail\r\n'
    script+=check_disk()
    script+='"%~dp0agent.exe" done R:\\ '+nonce+'\r\nwpeutil shutdown\r\nexit /b 0\r\n'
    script+=':fail\r\n"%~dp0agent.exe" failed R:\\ '+nonce+'\r\nexit /b 2\r\n'
    (folder/'run.cmd').write_bytes(script.encode('ascii'))
    subprocess.run(['xorriso','-as','mkisofs','-quiet','-J','-r','-V','XJNTFSTEST',
                    '-o',str(work/'payload.iso'),str(folder)],check=True)


def blank_gpt(disk,sector,nonce):
    total=DISK_BYTES//sector;table=bytes(128*128);pages=len(table)//sector
    def header(at,alternate,entries):
        result=bytearray(sector)
        struct.pack_into('<8sIIIIQQQQ16sQIII',result,0,b'EFI PART',0x10000,92,0,0,at,alternate,
                         CONTROL_LIMIT//sector,total-pages-2,uuid.UUID(nonce).bytes_le,entries,128,128,binascii.crc32(table))
        struct.pack_into('<I',result,16,binascii.crc32(result[:92]))
        return result
    mbr=bytearray(sector);mbr[450]=0xee;struct.pack_into('<II',mbr,454,1,total-1);mbr[510:512]=b'\x55\xaa'
    with disk.open('r+b') as output:
        for at,value in ((0,mbr),(sector,header(1,total-1,2)),(sector*2,table),
                         ((total-pages-1)*sector,table),((total-1)*sector,header(total-1,1,total-pages-1))):
            output.seek(at);output.write(value)


def control_events(disk,nonce,complete=False):
    events=[]
    with disk.open('rb') as source:
        source.seek(CONTROL_START)
        for slot in range((CONTROL_LIMIT-CONTROL_START)//CONTROL_RECORD):
            record=source.read(CONTROL_RECORD)
            if len(record)!=CONTROL_RECORD:raise ValueError('short test control region')
            if record[:8]!=b'XJWINLOG' or record[24:60]!=nonce.encode('ascii'):continue
            sequence,length,checksum=struct.unpack_from('<QII',record,8)
            if not sequence or (sequence-1)%((CONTROL_LIMIT-CONTROL_START)//CONTROL_RECORD)!=slot or length>CONTROL_RECORD-64:continue
            data=record[64:64+length]
            if binascii.crc32(data)!=checksum:continue
            try:value=json.loads(data)
            except (ValueError,UnicodeError):continue
            if isinstance(value,dict) or (isinstance(value,list) and value and all(
                    isinstance(entry,dict) and entry.get('event')=='entry' for entry in value)):
                events.append((sequence,value))
    events.sort()
    if complete and [sequence for sequence,value in events]!=list(range(1,len(events)+1)):
        raise ValueError('acceptance evidence has gaps or wrapped; the complete manifest is required')
    return [entry for sequence,value in events for entry in (value if isinstance(value,list) else [value])]


def extract_trace(disk,nonce,work):
    with disk.open('rb') as source:
        source.seek(2*1024*1024);header=source.read(512)
        if header[:8]!=b'XJNTRACE':return False
        assert header[16:52]==nonce.encode('ascii'),'trace nonce'
        length,checksum=struct.unpack_from('<II',header,8)
        assert 0<length<=2*1024*1024-512,'bounded trace length'
        data=source.read(length)
        assert len(data)==length and binascii.crc32(data)==checksum,'trace CRC'
    (work/'ntfs.etl').write_bytes(data)
    return True


def monitor(path,command):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(2);connection.connect(str(path))
        response=b''
        while not response.endswith(b'(qemu) '):
            block=connection.recv(4096)
            if not block:raise ConnectionError('QEMU monitor disconnected')
            response+=block
        connection.sendall((command+'\n').encode('ascii'))
        response=b''
        while not response.endswith(b'(qemu) '):
            block=connection.recv(65536)
            if not block:break
            response+=block
        return response.decode(errors='replace')


KEYS={' ':'spc','\\':'backslash',':':'shift-semicolon','.':'dot','/':'slash','-':'minus',
      '%':'shift-5','(':'shift-9',')':'shift-0','\n':'ret','"':'shift-apostrophe',
      '=':'equal','>':'shift-dot','&':'shift-7'}


def type_command(path,text):
    for character in text:
        if character in KEYS:key=KEYS[character]
        elif character.isascii() and character.isalnum():
            key='shift-'+character.lower() if character.isupper() else character
        else:raise ValueError('unsupported HMP character '+repr(character))
        monitor(path,'sendkey '+key+' 60')
        time.sleep(.1)


def entries(log):
    result=[]
    for line in log.splitlines():
        try:value=json.loads(line.strip())
        except (ValueError,UnicodeError):continue
        if isinstance(value,dict):result.append(value)
    return result


def run_vm(args,work,disk):
    # The monitor is a short owned /tmp path even if artifacts live on NTFS.
    import tempfile
    with tempfile.TemporaryDirectory(prefix='xj380-winpe-control-') as control:
        control=Path(control);sock=control/'monitor.sock';serial=work/'serial.log'
        variables=work/'OVMF_VARS.fd'
        shutil.copyfile('/usr/share/OVMF/OVMF_VARS_4M.fd',variables)
        command=['qemu-system-x86_64','-machine',args.machine,'-accel','tcg,thread=multi','-cpu',args.cpu,
                 '-smp',str(args.cpus),'-m','4096','-d','cpu_reset,guest_errors','-D',str(work/'cpu.log'),
                 '-drive','if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
                 '-drive','if=pflash,format=raw,file='+str(variables),'-display','none','-vga','std',
                 '-monitor','unix:'+str(sock)+',server=on,wait=off','-serial','file:'+str(serial),
                 '-no-reboot','-nic','none','-device','ich9-ahci,id=ahci',
                 '-drive','if=none,id=media,media=cdrom,format=raw,readonly=on,file='+str(args.media),
                 '-device','ide-cd,bus=ahci.0,drive=media,bootindex=0',
                 '-drive','if=none,id=payload,media=cdrom,format=raw,readonly=on,file='+str(work/'payload.iso'),
                 '-device','ide-cd,bus=ahci.1,drive=payload',
                 '-drive','if=none,id=data,format=raw,cache=writeback,file='+str(disk)]
        if args.legacy:
            # WinPE can use NVMe/4Kn data disks after a BIOS optical boot.
            # This also avoids firmware-specific optical key-prompt behavior.
            for item in ('if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd',
                         'if=pflash,format=raw,file='+str(variables)):
                at=command.index(item);del command[at-1:at+1]
        if args.sector_size==4096:
            command+=['-device','nvme,drive=data,serial=XJNTFS-P3,logical_block_size=4096,'
                                  'physical_block_size=4096,discard_granularity=4096']
        else:
            command+=['-device','ide-hd,bus=ahci.2,drive=data,serial=XJNTFS-P3']
        save(work/'command.json',command)
        with (work/'qemu.log').open('xb') as output:
            process=subprocess.Popen(command,stdout=output,stderr=output,stdin=subprocess.DEVNULL)
            start=time.monotonic();boot_key=False;next_key=start+.5;next_command=start+90;last_update=start;next_screen=start+2
            result={'phase':args.phase,'sector_size':args.sector_size,'passed':False,'termination':None}
            try:
                while time.monotonic()-start<args.timeout:
                    now=time.monotonic()
                    content=serial.read_text(errors='replace') if serial.exists() else ''
                    events=control_events(disk,args.nonce)
                    if any(e.get('event') in ('fail','script-fail') for e in events):
                        raise RuntimeError('Windows agent failed: '+content[-8000:])
                    if args.phase=='crash' and any(e.get('event')=='stress-progress' and
                                                  e.get('iteration',0)>=args.crash_iteration for e in events):
                        process.kill();process.wait(timeout=10)
                        result.update(passed=True,termination='host-hard-stop-during-Windows-metadata-workload')
                        break
                    if process.poll() is not None:
                        require=any(e.get('event')=='agent-pass' for e in events) and \
                                any(e.get('event')=='chkdsk' and e.get('code')==0 for e in events) and \
                                any(e.get('event')=='shutdown-request' for e in events)
                        if not require or process.returncode!=0:
                            raise RuntimeError('WinPE exited without successful checks: '+content[-6000:])
                        result.update(passed=True,termination='Windows-wpeutil-shutdown')
                        break
                    if args.legacy and now>=next_key and now-start<10 and sock.exists():
                        monitor(sock,'sendkey ret 150');next_key=now+.6
                    elif not args.legacy and not boot_key and sock.exists() and ('Press any key to boot' in content or now-start>=8):
                        monitor(sock,'sendkey ret 150');boot_key=True
                    if now>=next_screen and sock.exists():
                        screen=control/('screen-'+str(int(now-start))+'.ppm')
                        monitor(sock,'screendump '+str(screen))
                        if screen.exists():shutil.copyfile(screen,work/screen.name)
                        next_screen=now+(2 if now-start<120 else 15)
                    if now>=next_command and sock.exists() and not any(e.get('event')=='agent-start' for e in events):
                        monitor(sock,'sendkey shift-f10');time.sleep(2)
                        type_command(sock,'for %d in (c d e f g h i j k l m n o p q s t u v w y z) do '
                                          'if exist %d:\\run.cmd call %d:\\run.cmd\n')
                        monitor(sock,'screendump '+str(control/'screen.ppm'))
                        if (control/'screen.ppm').exists():shutil.copyfile(control/'screen.ppm',work/'screen.ppm')
                        next_command=now+80
                    if now-last_update>=30:
                        print('WinPE',args.phase,'waiting',int(now-start),'s; events',len(events),flush=True)
                        last_update=now
                    time.sleep(.2)
                else:raise TimeoutError('WinPE acceptance timeout; see '+str(work/'serial.log'))
            finally:
                if process.poll() is None:
                    try:monitor(sock,'screendump '+str(control/'screen.ppm'))
                    except (OSError,TimeoutError):pass
                    if (control/'screen.ppm').exists():shutil.copyfile(control/'screen.ppm',work/'screen.ppm')
                    process.kill();process.wait(timeout=10)
                result['events']=control_events(disk,args.nonce,complete=result['passed'])
                save(work/'result.json',result)
        return result


def run_vmware(args,work,disk):
    if args.sector_size!=512:raise ValueError('VMware 4Kn emulation has not been authenticated')
    executable='/mnt/c/Program Files (x86)/VMware/VMware Workstation/vmrun.exe'
    vmrun=[executable,'-T','ws'];vmx=work/'windows-ntfs.vmx';vmdk=work/'data.vmdk'
    if not 5900<=args.vnc_port<=5999:raise ValueError('owned VNC port must be in 5900..5999')
    def listeners():
        command='@(@(Get-NetTCPConnection -State Listen -LocalPort '+str(args.vnc_port)+ \
                ' -ErrorAction SilentlyContinue) | Select-Object LocalAddress,OwningProcess) | ConvertTo-Json -Compress'
        output=subprocess.check_output(['powershell.exe','-NoProfile','-NonInteractive','-Command',command],text=True).strip()
        value=json.loads(output) if output else []
        return value if isinstance(value,list) else [value]
    if listeners():raise RuntimeError('owned VNC port is already in use')
    password=uuid.uuid4().hex[:8]
    # A fresh relative flat extent lets the supervisor read only the reserved
    # evidence region. It never mounts or parses the live NTFS partition.
    vmdk.write_text('# Disk DescriptorFile\nversion=1\nencoding="UTF-8"\nCID='+uuid.uuid4().hex[:8]+
                    '\nparentCID=ffffffff\ncreateType="monolithicFlat"\nRW '+str(DISK_BYTES//512)+
                    ' FLAT "disk.img" 0\n# The Disk Data Base\nddb.adapterType = "ide"\n'
                    'ddb.geometry.cylinders = "260"\nddb.geometry.heads = "16"\nddb.geometry.sectors = "63"\n')
    settings={'.encoding':'UTF-8','config.version':'8','virtualHW.version':'20',
              'displayName':'XJ380 isolated NTFS acceptance','guestOS':'windows9-64',
              'firmware':'efi','uefi.secureBoot.enabled':'FALSE','memsize':'4096','numvcpus':'1',
              'uuid.action':'create','nvram':'test.nvram','hpet0.present':'TRUE',
              'mks.enable3d':'FALSE','svga.present':'TRUE','ethernet0.present':'FALSE',
              'floppy0.present':'FALSE','sound.present':'FALSE','usb.present':'FALSE',
              'ehci.present':'FALSE','usb_xhci.present':'FALSE','sata0.present':'TRUE',
              'sata0:0.present':'TRUE','sata0:0.fileName':'data.vmdk',
              'sata0:1.present':'TRUE','sata0:1.deviceType':'cdrom-image',
              'sata0:1.fileName':windows(args.media),'sata0:1.startConnected':'TRUE',
              'sata0:2.present':'TRUE','sata0:2.deviceType':'cdrom-image',
              'sata0:2.fileName':windows(work/'payload.iso'),'sata0:2.startConnected':'TRUE',
              'serial0.present':'TRUE','serial0.fileType':'file','serial0.fileName':windows(work/'serial.log'),
              'serial0.append':'FALSE','RemoteDisplay.vnc.enabled':'TRUE','RemoteDisplay.vnc.ip':'127.0.0.1',
              'RemoteDisplay.vnc.port':str(args.vnc_port),'RemoteDisplay.vnc.password':password,
              'bios.bootOrder':'cdrom,hdd','bios.hddOrder':'sata0:0'}
    vmx.write_text('\n'.join(key+' = "'+value+'"' for key,value in settings.items())+'\n')
    result={'phase':args.phase,'backend':'vmware','sector_size':512,'passed':False,'termination':None}
    owned_vmx=windows(vmx).lower().replace('\\\\','\\')
    def running():
        # A WSL interop transport error is not evidence that a guest stopped.
        # Re-query this same owned VM; never restart a guest on a lost poll.
        for attempt in range(3):
            try:
                listed=subprocess.check_output(vmrun+['list'],timeout=10).decode(errors='replace').lower().replace('\\\\','\\')
                return owned_vmx in listed
            except (subprocess.CalledProcessError,subprocess.TimeoutExpired):
                if attempt==2:raise
                time.sleep(.5)
    def keys(text='',shift=False,enter=False,capture=None):
        command=['powershell.exe','-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass',
                 '-File',windows(ROOT/'tests/ntfs_windows_vnc.ps1'),'-Port',str(args.vnc_port),'-Password',password]
        if text:command+=['-Text',text]
        if shift:command+=['-ShiftF10']
        if enter:command+=['-Enter']
        if capture:command+=['-Capture',windows(capture)]
        completed=subprocess.run(command,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=40)
        with (work/'vnc.log').open('ab') as output:output.write(completed.stdout)
        if completed.returncode:raise RuntimeError('Owned VNC command failed; see '+str(work/'vnc.log'))
    try:
        with (work/'start.log').open('wb') as output:
            subprocess.run(vmrun+['start',windows(vmx),'nogui'],check=True,stdout=output,stderr=output,timeout=60)
        # Authenticate the console before sending keys. The fresh VM log gives
        # its host PID; every listener must belong to it and bind loopback only.
        found=re.search(r'Log for VMware Workstation pid=(\d+) ',(work/'vmware.log').read_text(errors='replace'))
        if not found:raise RuntimeError('owned VMware process identity is unavailable')
        process_id=int(found[1]);bound=listeners()
        if not bound or any(item['LocalAddress']!='127.0.0.1' or item['OwningProcess']!=process_id for item in bound):
            raise RuntimeError('VNC listener does not belong to the isolated loopback VM')
        save(work/'console-identity.json',{'pid':process_id,'listeners':bound,'vmx':str(vmx)})
        start=time.monotonic();next_key=start;next_command=start+55;last_update=start;next_screen=start+10
        while time.monotonic()-start<args.timeout:
            now=time.monotonic();serial=work/'serial.log'
            content=serial.read_text(errors='replace') if serial.exists() else '';events=control_events(disk,args.nonce)
            if any(e.get('event') in ('fail','script-fail') for e in events):
                raise RuntimeError('Windows agent failed: '+content[-8000:])
            if args.phase=='crash' and any(e.get('event')=='stress-progress' and
                                          e.get('iteration',0)>=args.crash_iteration for e in events):
                subprocess.run(vmrun+['stop',windows(vmx),'hard'],check=True,timeout=30)
                result.update(passed=True,termination='host-hard-stop-during-Windows-metadata-workload');break
            if not running():
                require=any(e.get('event')=='agent-pass' for e in events) and \
                        any(e.get('event')=='chkdsk' and e.get('code')==0 for e in events) and \
                        any(e.get('event')=='shutdown-request' for e in events)
                if not require:raise RuntimeError('VMware WinPE stopped before acceptance: '+content[-4000:])
                result.update(passed=True,termination='Windows-wpeutil-shutdown');break
            if now>=next_key and now-start<12:
                keys(enter=True);next_key=now+1
            if now>=next_command and not any(e.get('event')=='agent-start' for e in events):
                keys('for %d in (c d e f g h i j k l m n o p q s t u v w y z) do '
                     'if exist %d:\\run.cmd call %d:\\run.cmd',shift=True,enter=True)
                next_command=now+70
            if now>=next_screen:
                try:keys(capture=work/('screen-'+str(int(now-start))+'.png'))
                except RuntimeError:
                    # A completed wpeutil shutdown can close VNC between the
                    # running() check and capture. The next poll validates the
                    # actual guest result; live console failures still fail.
                    if running():raise
                next_screen=now+20
            if now-last_update>=30:
                print('VMware WinPE',args.phase,'waiting',int(now-start),'s; events',len(events),flush=True)
                last_update=now
            time.sleep(.5)
        else:raise TimeoutError('VMware WinPE acceptance timeout')
    finally:
        if running():subprocess.run(vmrun+['stop',windows(vmx),'hard'],check=True,timeout=30)
        result['events']=control_events(disk,args.nonce,complete=result['passed'])
        save(work/'result.json',result)
    return result


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--media',type=Path,required=True,help='read-only Windows 10/11 installation ISO copy')
    parser.add_argument('--work',type=Path,required=True,help='new owned artifact directory on a Windows drive')
    parser.add_argument('--phase',choices=('seed','native-core','native-vfs','manifest','crash','diagnostic-repair',
                                        'trace-manifest'),required=True)
    parser.add_argument('--source',type=Path,help='regular 128 MiB raw disk; copied before guest access')
    parser.add_argument('--nonce',help='seed marker UUID, required when using --source')
    parser.add_argument('--sector-size',type=int,choices=(512,4096),default=512)
    parser.add_argument('--cpu',default='qemu64',help='emulated CPU; newer Windows media may require max')
    parser.add_argument('--cpus',type=int,default=1)
    parser.add_argument('--machine',choices=('q35','pc'),default='q35')
    parser.add_argument('--legacy',action='store_true',help='boot the WinPE optical medium through SeaBIOS')
    parser.add_argument('--backend',choices=('qemu','vmware'),default='qemu')
    parser.add_argument('--vnc-port',type=int,default=5958)
    parser.add_argument('--crash-iteration',type=int,default=512)
    parser.add_argument('--growth-files',type=int,default=0,help='number of VFS growth files expected in native-vfs')
    parser.add_argument('--timeout',type=int,default=600)
    args=parser.parse_args()
    assert 16<=args.crash_iteration<=3072 and args.crash_iteration%16==0,'bounded stress checkpoint required'
    assert not (ROOT/'.dontclean').exists(),'workspace .dontclean marker is present'
    args.media=args.media.resolve(strict=True)
    assert stat.S_ISREG(args.media.stat().st_mode) and args.media.suffix.lower()=='.iso'
    work=args.work.resolve();assert not work.exists(),'a fresh artifact directory is required'
    assert re.match(r'^/mnt/[a-z]/',str(work)),'Windows SDK agent build requires a Windows drive path'
    if args.source:
        args.source=args.source.resolve(strict=True)
        assert stat.S_ISREG(args.source.stat().st_mode) and args.source.stat().st_size==DISK_BYTES
        assert args.nonce and str(uuid.UUID(args.nonce))==args.nonce
        if args.phase=='trace-manifest':
            assert args.sector_size==512,'trace installer currently authenticates 512-byte sectors only'
            partition(args.source,args.sector_size)
    else:assert args.phase=='seed','all later phases require a copied source disk'
    for tool in ('qemu-system-x86_64','xorriso','cmd.exe','wslpath'):
        assert shutil.which(tool),'missing separate host tool '+tool
    work.mkdir(parents=True,exist_ok=False)
    nonce=args.nonce or str(uuid.uuid4());args.nonce=nonce;media_hash=sha(args.media)
    report={'nonce':nonce,'media':str(args.media),'media_sha256':media_hash,'phase':args.phase,
            'source':str(args.source) if args.source else None,'sector_size':args.sector_size}
    if args.source:report['source_sha256']=sha(args.source)
    save(work/'input.json',report)
    disk=work/'disk.img'
    if args.source and args.phase!='trace-manifest':
        with args.source.open('rb') as source,disk.open('xb') as destination:
            shutil.copyfileobj(source,destination,1024*1024)
        with disk.open('r+b') as output:
            output.seek(CONTROL_START);output.write(bytes(CONTROL_LIMIT-CONTROL_START))
    else:
        with disk.open('xb') as output:output.truncate(DISK_BYTES)
        blank_gpt(disk,args.sector_size,nonce)
    assert 0<=args.growth_files<=1000
    build_agent(work);payload(work,args.phase,nonce,args.growth_files,args.source)
    result=None
    try:
        result=run_vmware(args,work,disk) if args.backend=='vmware' else run_vm(args,work,disk)
        assert result['passed'],result
        if args.phase in ('diagnostic-repair','trace-manifest'):
            result.update(passed=False,diagnostic_completed=True,diagnostic_only=True)
            save(work/'result.json',result)
    finally:
        try:
            if args.phase=='trace-manifest':
                exported=extract_trace(disk,nonce,work)
                if result and result.get('diagnostic_completed'):assert exported,'diagnostic trace is missing'
        finally:
            assert sha(args.media)==media_hash,'installation ISO changed'
            if args.source:assert sha(args.source)==report['source_sha256'],'source disk changed'
    print('Windows diagnostic artifacts:' if args.phase in ('diagnostic-repair','trace-manifest') else
          'Windows acceptance artifacts:',work,flush=True)


if __name__=='__main__':
    def interrupted(signum,frame):raise KeyboardInterrupt('test supervisor interrupted')
    signal.signal(signal.SIGTERM,interrupted)
    main()
