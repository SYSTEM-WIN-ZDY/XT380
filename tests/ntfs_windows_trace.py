#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Decode private WinPE ETW artifacts; reports diagnostics, never acceptance."""
import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET

from run_ntfs_windows import extract_trace, save, windows


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case',type=Path)
    args=parser.parse_args();case=args.case.resolve(strict=True)
    source=json.loads((case/'input.json').read_text())
    assert source['phase']=='trace-manifest','only owned diagnostic cases are decoded'
    assert extract_trace(case/'disk.img',source['nonce'],case),'no complete trace export'
    def literal(path):return "'"+windows(path).replace("'","''")+"'"
    command=('Get-WinEvent -Path '+literal(case/'ntfs.etl')+' -Oldest | ForEach-Object {'
             '[pscustomobject]@{Id=$_.Id;Provider=$_.ProviderName;Message=$_.Message;Xml=$_.ToXml()}} '
             '| ConvertTo-Json -Depth 4 | Out-File -LiteralPath '+literal(case/'ntfs-events.json')+' -Encoding utf8')
    subprocess.run(['powershell.exe','-NoProfile','-NonInteractive','-Command',command],check=True,capture_output=True)
    events=json.loads((case/'ntfs-events.json').read_text(encoding='utf-8-sig'))
    if not isinstance(events,list):events=[events]
    namespace={'e':'http://schemas.microsoft.com/win/2004/08/events/event'}
    details=[]
    for event in events:
        if event['Id'] not in (55,98,100,305):continue
        root=ET.fromstring(event['Xml'])
        data={item.attrib.get('Name'):item.text for item in root.findall('.//e:EventData/e:Data',namespace)}
        details.append({'provider':event['Provider'],'id':event['Id'],'data':data})
    result={'diagnostic_only':True,'acceptance':False,'events':len(events),
            'event_counts':dict(Counter(event['Id'] for event in events)), 'mount_diagnostics':details}
    save(case/'ntfs-diagnostic-summary.json',result)
    print(json.dumps(result,indent=2,ensure_ascii=True))


if __name__=='__main__':main()
