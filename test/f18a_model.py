#!/usr/bin/env python3
"""Model the kernel F18A probe (src/kernel.asm f18a_probe) against a
stock TMS9918A and an F18A register model. Asserts: stock ends with
vdp_init registers and no palette change; F18A ends relocked with the
plugin palette loaded and VR30=32. Palette bytes are read from each
plugin's kernel.asm so the test tracks the shipped table."""
import re, sys, pathlib

class Stock:
    def __init__(self): self.reg=[0]*8; self.vram=bytearray(16384); self.addr=0; self.latch=None; self.pal=None
    def ctrl(self,b):
        if self.latch is None: self.latch=b; return
        v,second=self.latch,b; self.latch=None
        if second&0x80: self.reg[second&7]=v
        else: self.addr=((second&0x3f)<<8)|v
    def data_w(self,b): self.vram[self.addr&0x3fff]=b; self.addr=(self.addr+1)&0x3fff
    def data_r(self): v=self.vram[self.addr&0x3fff]; self.addr=(self.addr+1)&0x3fff; return v
    def status(self): self.latch=None; return 0x00  # F cleared by first read in probe

class F18A(Stock):
    def __init__(self,sr1=0xE0,gpu=True):
        super().__init__(); self.unlocked=False; self.pal=[0]*64; self.sr1=sr1; self.gpu=gpu
        self.sr_sel=0; self.dpm=False; self.pal_idx=0; self.pal_auto=False; self.pal_half=None
        self.reg64=[0]*64; self.unlock_half=False
    def ctrl(self,b):
        if self.latch is None: self.latch=b; return
        v,second=self.latch,b; self.latch=None
        if not second&0x80: self.addr=((second&0x3f)<<8)|v; return
        r=second&0x3f
        if r==57:
            if self.unlocked: self.unlocked=False; self.unlock_half=False
            elif v==0x1C and self.unlock_half: self.unlocked=True; self.unlock_half=False
            elif v==0x1C: self.unlock_half=True
            else: self.unlock_half=False
            if not self.unlocked: self.reg[1]=v  # alias while locked
            return
        if r>7 and not self.unlocked:
            self.reg[r&7]=v; return
        self.reg64[r]=v
        if r<8: self.reg[r]=v
        if r==15: self.sr_sel=v&15
        if r==47:
            self.dpm=bool(v&0x80); self.pal_auto=bool(v&0x40); self.pal_idx=v&63; self.pal_half=None
        if r==55 and self.gpu:  # GPU runs LI/MOV: overwrite first word
            pc=(self.reg64[54]<<8)|v
            self.vram[pc]=0x12; self.vram[pc+1]=0x34
    def data_w(self,b):
        if self.dpm:
            if self.pal_half is None: self.pal_half=b
            else:
                self.pal[self.pal_idx]=((self.pal_half&15)<<8)|b; self.pal_half=None
                if self.pal_auto: self.pal_idx=(self.pal_idx+1)&63
                else: self.dpm=False
            return
        super().data_w(b)
    def status(self):
        self.latch=None; self.dpm=False
        return self.sr1 if (self.unlocked and self.sr_sel==1) else 0x00

def regw(vdp,v,r): vdp.ctrl(v); vdp.ctrl(0x80|r)
def probe(vdp,pal):
    flag=0
    for v,r in [(0,57),(0x1C,57),(0x1C,57),(0x80,1)]: regw(vdp,v,r)
    regw(vdp,1,15); vdp.status(); d=vdp.status(); regw(vdp,0,15)
    if d&0xE0==0xE0: flag=4
    else:
        vdp.ctrl(0x10); vdp.ctrl(0x1C|0x40)
        for b in [2,0,0x12,0x34,0xC8,0,0x1C,0x10,3,0x40]: vdp.data_w(b)
        regw(vdp,0x1C,54); regw(vdp,0x10,55)
        vdp.ctrl(0x10); vdp.ctrl(0x1C)
        if vdp.data_r()==0x12: flag=4
        else: return flag
    regw(vdp,0xC0,47)
    for b in pal: vdp.data_w(b)
    regw(vdp,0,47); regw(vdp,32,30); regw(vdp,0,57)  # relock
    return flag

def vdp_init(vdp):
    for v,r in [(2,0),(0x80,1),(6,2),(0xFF,3),(3,4),(0x36,5),(7,6),(1,7)]: regw(vdp,v,r)

for name,path in [('YARG','/home/hatch/workspace/parrot-yarg/src/kernel.asm'),
                  ('VZ200','/home/hatch/workspace/parrot-vz200/src/kernel.asm')]:
    s=pathlib.Path(path).read_text()
    pal=[int(x,16) for x in re.search(r'f18a_pal:\s+DB\s+([0-9A-Fa-fx,]+)',s).group(1).split(',')]
    assert len(pal)==32
    want=[((pal[i]&15)<<8)|pal[i+1] for i in range(0,32,2)]
    st=Stock(); assert probe(st,pal)==0; vdp_init(st)
    assert st.reg==[2,0x80,6,0xFF,3,0x36,7,1], (name,st.reg)
    for label,chip in [('F18A SR1',F18A()),('Pico9918 SR1',F18A(sr1=0xE8)),
                       ('F18A SR1-broken GPU',F18A(sr1=0x00)),
                       ('F18A left-unlocked',None)]:
        if chip is None:
            chip=F18A(); chip.unlocked=True
        assert probe(chip,pal)==4, (name,label)
        assert chip.pal[:16]==want, (name,label,chip.pal[:16],want)
        assert chip.reg64[30]==32 and not chip.unlocked and not chip.dpm
        vdp_init(chip); assert chip.reg==[2,0x80,6,0xFF,3,0x36,7,1]
    print(name,'stock OK, F18A/Pico/GPU-fallback/left-unlocked OK, palette', ' '.join(f'{v:03X}' for v in want))
print('F18A model test PASS')
