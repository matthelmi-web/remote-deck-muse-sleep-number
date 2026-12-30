"""Run the exact portable Fuzion codec and edit rules against independent frames."""
import os, pathlib, subprocess, tempfile, zlib
from pathlib import Path

def frame(command):
    payload = command.encode("ascii")
    plain = b"fUzIoN" + (len(payload)+14).to_bytes(4,"little") + payload
    return plain + zlib.crc32(plain).to_bytes(4,"little")

def array(data):
    return "{" + ",".join(str(x) for x in data) + "}"

def test(folder):
    lines = ['#include "fuzion_protocol.h"', '#define assert(c) do { if (!(c)) { fprintf(stderr,"failed line %d\\n",__LINE__); return 1; } } while (0)', 'int main(void) {',
             'uint8_t buf[512]; int v = -1;']
    cases = 0
    for side, name in enumerate(("left","right")):
        for level in [None,*range(5,101,5)]:
            data=frame(f"SNCG {name}" if level is None else f"PSNS {name} {level}")
            lines.extend(['{','const uint8_t ref[]='+array(data)+';',
                          f'assert(fz_request(buf,sizeof(buf),{side},{int(level is not None)},{level or 0})==sizeof(ref));',
                          'assert(!memcmp(buf,ref,sizeof(ref)));','}'])
            cases+=1
    for level in [-1,0,1,4,6,42,99,101,105]:
        lines.append(f'assert(!fz_request(buf,sizeof(buf),1,true,{level}));')
        cases+=1
    for msg, expected in [('PASS:ACK 0 44 55',55),('PASS: 0 99 5',5),('PASS: ACK 0 33 100\r\n',100),
                          ('PASS:0 -9 5',5),('PASS:false 12.5 85',85),('PASS:idle 90 100\t\r\n',100),
                          ('PASS:true 20 45',-2),('PASS:1 20 45',-2),('PASS:ACK\t0 90 100',100),
                          ('PASS:0 3 101',-1),('PASS:0 1 99',-1),('PASS:0 9 0',-1),
                          ('PASS:0 4 15 junk',-1),('PASS:ACK',-1),('FAIL:0 0 50',-1),('PASS:0 4',-1),
                          ('PASS:0 4 -5',-1),('PASS:0 4 50.0',-1),('PASS:ACK_BAD 0 4 50',-1)]:
        data=frame(msg)
        lines.extend(['{','uint8_t ref[]='+array(data)+';',
                      'for (size_t i=0;i<sizeof(ref);i++) assert(!fz_reply(ref,i));',
                      'for (size_t i=0;i<sizeof(ref);i++) {ref[i]^=1;assert(!fz_reply(ref,sizeof(ref)));ref[i]^=1;}',
                      'int rc=fz_read_level(fz_reply(ref,sizeof(ref)),&v);',
                      ('assert(rc==0 && v==%d);'%expected if expected>0 else f'assert(rc=={1 if expected==-2 else -1});'),'}'])
        cases+=1
    # Trailing NUL inside valid CRC-protected payload is tolerated.
    nul_data = frame('PASS:ACK 0 90 65\x00')
    lines.extend(['{','uint8_t ref[]='+array(nul_data)+';',
                  'assert(fz_read_level(fz_reply(ref,sizeof(ref)),&v)==0 && v==65);','}'])
    cases+=1
    lines.extend(['const int a[]={30,40}, b[]={30,45};',
                  'assert(!fz_request(buf,sizeof(buf),2,true,50));',
                  'assert(!fz_request(buf,15,1,true,50));',
                  'assert(!fz_check_edit(0,35,true,false,a,a));',
                  'assert(!fz_check_edit(1,35,true,false,a,a));',
                  'assert(!strcmp(fz_check_edit(0,35,true,false,a,b),"stale"));',
                  'assert(!strcmp(fz_check_edit(0,35,false,false,a,a),"stale"));',
                  'assert(!strcmp(fz_check_edit(1,40,true,false,a,a),"stale"));',
                  'assert(!strcmp(fz_check_edit(0,35,true,true,a,a),"busy"));',
                  'assert(!strcmp(fz_check_edit(2,35,true,false,a,a),"invalid"));',
                  'return 0;}'])
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temp:
        t=Path(temp)
        (t/'test.c').write_text('\n'.join(lines))
        zig=Path('tts_work/deck_fuzion/test_tools/ziglang/zig.exe').resolve()
        cc = [str(zig),'cc'] if zig.exists() else [os.environ.get('CC','cc')]
        exe=t/('test.exe' if os.name=='nt' else 'test')
        subprocess.run([*cc,'-std=c11','-O1','-Wall','-Wextra','-Werror','-I',str(folder.resolve()),str(t/'test.c'),'-o',str(exe)],cwd=folder.resolve(),check=True)
        subprocess.run([str(exe)],cwd=t,check=True)
    print(cases+9,"Fuzion test cases passed, including truncation, bit damage, negative ambient, and trailing NUL.")
if __name__=="__main__":
    import sys
    test(Path(sys.argv[1]) if len(sys.argv)>1 else Path(__file__).resolve().parent/'main')
