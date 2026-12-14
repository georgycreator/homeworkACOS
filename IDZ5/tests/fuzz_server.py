"""fuzz_server.py HOST PORT СЕКУНДЫ [SEED] — заливает сервер случайными и мутированными датаграммами:
случайные байты, корректные заголовки со случайными/граничными полями, команды всех ролей,
сеансы с верным sid. Сервер не должен падать, а честные участники — страдать."""
import sys, time, random, os, struct, socket
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from udp_tool import *
host,port,dur=sys.argv[1],int(sys.argv[2]),float(sys.argv[3])
random.seed(int(sys.argv[4]) if len(sys.argv)>4 else 1)
CMDS=["HELLO observer","HELLO gun-A","HELLO gun-B","HELLO side-A","HELLO side-B","HELLO","HELLO x y z","ACK 3","ACK -1","ACK 99999999999","RESUPPLY 5 5","RESUPPLY 0 0","RESUPPLY -1 1",
 "SHOT 5 R 1 1 0 1 1","SHOT 5 H 0 0 99 4294967295 2000000000","SHOT 5 R -1 -1 -1 0 0","SHOT","SHOT a b c d e f g","PASS 1","PASS","PONG","BYE","END 0 0","TICK 1","STATE x 1","\x00\x01\x02","А"*300,"A"*1190]
VALS=[0,1,2,31,32,33,0x7FFFFFFF,0x80000000,0xFFFFFFFE,0xFFFFFFFF]
socks=[socket.socket(socket.AF_INET,socket.SOCK_DGRAM) for _ in range(40)]
for s in socks: s.bind(("127.0.0.1",0)); s.setblocking(False)
sessions=[{"sock":s,"sid":random.getrandbits(32),"seq":0} for s in socks]
def pkt(sess=None):
    r=random.random()
    if r<0.15: return os.urandom(random.choice([0,1,19,20,21,200,1420,1421,2000]))
    typ=random.choice([DATA,DATA,DATA,ACK,RST,0,4,255])
    payload=b""
    if typ==DATA or random.random()<0.1:
        lines=[random.choice(CMDS) for _ in range(random.randint(0,6))]
        payload="\n".join(lines).encode(errors="ignore")
        if random.random()<0.9: payload+=b"\n"
        if random.random()<0.05: payload=os.urandom(random.randint(0,1400))
    if typ==ACK and random.random()<0.9: payload=b""
    sid=sess["sid"] if sess and random.random()<0.85 else random.getrandbits(32)
    if sess and typ==DATA and random.random()<0.6:
        seq=sess["seq"]; sess["seq"]+=1
    else: seq=random.choice(VALS+[random.getrandbits(32)])
    ln=len(payload) if random.random()<0.95 else random.choice(VALS)&0xFFFF
    hdr=HDR.pack(MAGIC if random.random()<0.97 else random.getrandbits(8),typ&0xFF,ln&0xFFFF,sid,seq,random.choice(VALS+[random.getrandbits(32)]),random.choice(VALS+[random.getrandbits(32)]))
    return hdr+payload[:1500]
end=time.time()+dur; n=0
while time.time()<end:
    sess=random.choice(sessions)
    try: sess["sock"].sendto(pkt(sess),(host,port)); n+=1
    except Exception: pass
    if n%50==0:
        for s in socks:
            try:
                while True: s.recvfrom(65535)
            except Exception: pass
    if n%2000==0: time.sleep(0.01)
print("отправлено датаграмм:",n)
