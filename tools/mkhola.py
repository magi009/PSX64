# Genera hola.exe: un PS-X EXE minimo que imprime un saludo por el TTY de la BIOS.
# Uso: python3 tools/mkhola.py hola.exe   (luego copialo a sd:/psx/test.exe)
import struct,sys
def I(op,rs,rt,imm): return (op<<26)|(rs<<21)|(rt<<16)|(imm&0xffff)
def R(fn,rs,rt,rd,sh=0): return (rs<<21)|(rt<<16)|(rd<<11)|(sh<<6)|fn
S0,A0,T1=16,4,9
base=0x80010000
prog=[]
prog+= [I(0x0F,0,S0,0x8001), I(0x0D,S0,S0,0)]  # ori patched later
loop=len(prog)
prog+= [I(0x24,S0,A0,0), 0, None, 0, I(0x09,0,T1,0x3C), (3<<26)|(0xA0>>2), 0, I(0x09,S0,S0,1), (2<<26)|(((base+loop*4)&0x0fffffff)>>2), 0]
end=len(prog)
prog+= [(2<<26)|(((base+end*4)&0x0fffffff)>>2), 0]
bi=loop+2
prog[bi]=I(0x04,A0,0,end-(bi+1))
msg=b"\nHola desde PSX64! El EXE se cargo bien.\n\0"
stroff=len(prog)*4
prog[1]=I(0x0D,S0,S0,stroff)
code=b''.join(struct.pack('<I',w) for w in prog)+msg
code+=b'\0'*((-len(code))%0x800)
hdr=bytearray(0x800); hdr[0:8]=b'PS-X EXE'
struct.pack_into('<IIII',hdr,0x10,base,0,base,len(code))
struct.pack_into('<II',hdr,0x30,0x801FFFF0,0)
open(sys.argv[1],'wb').write(bytes(hdr)+code)
