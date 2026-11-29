#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Independent canonical-tool and native byte mutation qualification."""
import sys, subprocess, tempfile, pathlib, struct, hashlib, collections
module=pathlib.Path(sys.argv[1]).resolve()
width=int(sys.argv[2])
runner=pathlib.Path(sys.argv[3]).resolve()
mode=sys.argv[4]
size=1474560 if width==12 else 16777216
def call(*args):
    subprocess.run([str(x) for x in args],check=True)
def word(b,i): return int.from_bytes(b[i:i+2],"little")
def dword(b,i): return int.from_bytes(b[i:i+4],"little")
def p16(b,i,x): b[i:i+2]=x.to_bytes(2,"little")
def p32(b,i,x): b[i:i+4]=x.to_bytes(4,"little")
def geometry(b):
    ss=word(b,11); fat=word(b,14)*ss; span=word(b,22)*ss
    root=fat+b[16]*span; end=root+word(b,17)*32
    data=(end+ss-1)//ss*ss
    return fat,root,end,data,ss*b[13]
def inventory(b):
    fat,root,end,data,unit=geometry(b)
    result=collections.Counter()
    for i in range(root,end,32):
        if not b[i]: break
        if b[i]==229 or b[i+11]&24: continue
        left=dword(b,i+28); c=word(b,i+26); seen=set(); out=bytearray()
        while left:
            assert c>=2 and c not in seen
            seen.add(c); take=min(unit,left); start=data+(c-2)*unit
            assert start+take<=len(b); out+=b[start:start+take]; left-=take
            if width==16: c=word(b,fat+2*c)
            else:
                v=word(b,fat+c+c//2);c=(v>>4) if c&1 else (v&4095)
        result[hashlib.sha256(out).digest()]+=1
    return result
def make(path):
    with path.open("wb") as f: f.truncate(size)
    call("mkfs.fat","-F",width,"-n","CHECK",path)
def verify(path):
    old=hashlib.sha256(path.read_bytes()).digest()
    call("fsck.fat","-n",path)
    assert old==hashlib.sha256(path.read_bytes()).digest()
with tempfile.TemporaryDirectory() as td:
    t=pathlib.Path(td); src=t/"source"; src.write_bytes(hashlib.shake_256(b"FAT v1 qualification").digest(32771))
    if mode=="exchange":
        for action in ("produce","consume"):
            p=t/(action+".img")
            if action=="consume":
                make(p);call("mcopy","-i",p,src,"::/Foreign long name.bin")
            call(runner,module,width,action,p,src);verify(p)
            out=t/(action+".bin");call("mcopy","-i",p,"::/Native long name.bin",out)
            assert out.read_bytes()==src.read_bytes()
    elif mode=="corruption":
        p=t/"clean.img";make(p);call("mmd","-i",p,"::/SUB")
        for name in ("FIRST.BIN","SECOND.BIN","A long native name.bin"):
            call("mcopy","-i",p,src,"::/"+name)
        baseline=p.read_bytes();expected=inventory(baseline);assert sum(expected.values())==3
        for case in range(13):
            b=bytearray(baseline);fat,root,end,data,unit=geometry(b)
            entries=list(range(root,end,32))
            first=next(i for i in entries if b[i:i+11]==b"FIRST   BIN")
            second=next(i for i in entries if b[i:i+11]==b"SECOND  BIN")
            sub=next(i for i in entries if b[i:i+11]==b"SUB        ")
            label=next(i for i in entries if b[i+11]==8)
            lfn=[i for i in entries if b[i+11]==15];assert lfn
            if case==0: b[fat]=0
            elif case==1: p32(b,sub+28,9)
            elif case==2: b[lfn[0]+12]=2
            elif case==3: p16(b,lfn[0]+26,7)
            elif case==4:
                for i in lfn: b[i+13]^=0x40
            elif case==5:
                i=next(i for i in entries if b[i]==0);b[i:i+32]=b[lfn[0]:lfn[0]+32]
            elif case==6: b[second:second+11]=b[first:first+11]
            elif case==7: b[first]=ord("*")
            elif case==8: p16(b,data+(word(b,sub+26)-2)*unit+26,0)
            elif case==9: p16(b,data+(word(b,sub+26)-2)*unit+58,word(b,sub+26))
            elif case==10: b[43:54]=b"DIFFERENT  "
            elif case==11: b[label]=229
            elif case==12: b[label]=ord("*")
            image=t/("damage-%02d.img"%case);image.write_bytes(b)
            prior=image.read_bytes()
            result=subprocess.run(["fsck.fat","-n",str(image)],capture_output=True)
            assert result.returncode in (0,1) and image.read_bytes()==prior
            call(runner,module,width,"repair",image);verify(image)
            assert inventory(image.read_bytes())==expected
            call(runner,module,width,"recheck",image);verify(image)
            assert inventory(image.read_bytes())==expected
            print("PASS: independent corruption case",case,flush=True)
    else: raise ValueError(mode)
