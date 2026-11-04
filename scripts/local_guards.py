"""BilalReloaded v0.8.0 crash guards, GPL-2.0-or-later; applied only to prepared memory.

Every pattern must be unique, every write's original bytes must match, and writes
must not overlap existing cheat patches. The original game dump is never changed.
"""
import json
import os
from pathlib import Path
import struct
import cheats
import prepare

def compile_guards(path):
    path=Path(path)
    table=json.loads(Path(__file__).with_name('local_guards.json').read_text())
    elf,_,headers,_,_=prepare.parse_self(path.read_bytes())
    writes=[]
    for guard in table.get(path.name,[]):
        knob='BB_LIGHT_ORTHO_GUARD' if 'light camera' in guard['name'] else 'BB_JOB_PARAMS_GUARD'
        if os.environ.get(knob)=='0': continue
        pending=[]
        valid=True
        for group in guard['groups']:
            pattern=bytes.fromhex(group['pattern'])
            matches=[]
            for h in headers:
                if h['type'] != 1 or not h['flags'] & 1: continue
                segment=elf[h['offset']:h['offset']+h['filesz']]
                pos=segment.find(pattern)
                while pos>=0:
                    matches.append(h['vaddr']+pos)
                    pos=segment.find(pattern,pos+1)
            if len(matches)!=1:
                valid=False; break
            for offset,old,new in group['writes']:
                address=matches[0]+offset
                old,new=bytes.fromhex(old),bytes.fromhex(new)
                if len(old)!=len(new) or cheats.image_bytes(elf,headers,address,len(old))!=old:
                    valid=False; break
                pending.append((address,new))
        if valid:
            writes.extend(pending)
            print('Local guard: '+guard['name'])
        else:
            print('Local guard skipped (code differs): '+guard['name'])
    return writes

def build(path,out_dir,existing=None):
    writes=[]
    if existing:
        data=Path(existing).read_bytes()
        if data[:8]!=b'BBPATCH2': raise ValueError('Invalid existing patch file')
        base,count=struct.unpack_from('<QQ',data,8)
        if base: raise ValueError('Expected image-relative patches')
        pos=24
        for _ in range(count):
            address,size=struct.unpack_from('<QQ',data,pos); pos+=16
            writes.append((address,data[pos:pos+size])); pos+=size
        if pos!=len(data): raise ValueError('Invalid patch length')
    for address,data in compile_guards(path):
        if any(address<at+len(value) and at<address+len(data) for at,value in writes):
            raise ValueError('Local guard overlaps another patch')
        writes.append((address,data))
    if not writes: return None
    out=Path(out_dir)/'local-guards.bin'
    cheats.write_patch_file(out,writes)
    return out
