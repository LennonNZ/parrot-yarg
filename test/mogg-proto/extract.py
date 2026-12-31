import struct,sys,os
def off(base,shift,block):
 b=block
 for lev in (170,28900,4913000):
  b+=((block+lev)//lev)<<shift
  if block<lev: break
 return base+b*4096
def nxt(data,base,shift,block):
 table=block//170*170; h=off(base,shift,table)-(4096<<shift)
 if table and table%28900==0: h-=4096<<shift
 e=data[h+(block%170)*0x18:h+(block%170)*0x18+24]
 return (e[21]<<16)|(e[22]<<8)|e[23]
for path in sys.argv[1:]:
 d=open(path,'rb').read(); hs=struct.unpack('>I',d[0x340:0x344])[0]; base=(hs+0xfff)&~0xfff
 vd=d[0x379:0x379+16]; shift=0 if base==0xb000 or vd[2]&1 else 1
 ftc=vd[3]|vd[4]<<8; ftb=vd[5]|vd[6]<<8|vd[7]<<16
 print(os.path.basename(path),len(d),'base',hex(base),'shift',shift,'ft',ftc,ftb)
 for t in range(ftc):
  tbl=d[off(base,shift,ftb+t):off(base,shift,ftb+t)+4096]
  for i in range(64):
   e=tbl[i*64:(i+1)*64]; name=e[:40].split(b'\0')[0].decode('latin1')
   if not name or e[0x28]&0x80: continue
   start=e[0x2f]|e[0x30]<<8|e[0x31]<<16; size=struct.unpack('>I',e[0x34:0x38])[0]; cons=bool(e[0x28]&0x40)
   print(' ',name,size,'block',start,'consec',cons)
   if name.endswith('.mogg'):
    out=bytearray(); block=start
    while len(out)<size:
     o=off(base,shift,block); out+=d[o:o+min(4096,size-len(out))]
     if len(out)>=size: break
     block=block+1 if cons else nxt(d,base,shift,block)
    fn='/tmp/yarg-proto/'+os.path.basename(path)+'.mogg'; open(fn,'wb').write(out)
    print('  mogg hdr',out[:16].hex(),'ver/hdrsize',struct.unpack('<II',out[:8]))
