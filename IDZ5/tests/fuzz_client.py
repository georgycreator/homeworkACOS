"""fuzz_client.py SEED СЕКУНДЫ — «поддельный сервер»: печатает свой порт, дожидается HELLO клиента и
шлёт ему корректный транспорт, но случайное прикладное содержимое (все команды сервера со
странными аргументами). Клиент не должен падать."""
import sys, socket, random, time, struct
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from udp_tool import HDR, MAGIC, DATA, ACK
seed=int(sys.argv[1]); dur=float(sys.argv[2]); random.seed(seed)
s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.bind(("127.0.0.1",0)); print(s.getsockname()[1],flush=True)
NUM=["0","1","-1","5","99999999999","4294967295","2147483648","abc","","1e9","-0","7"]
def n(): return random.choice(NUM)
def line():
    c=random.choice(["WELCOME","CFG","STATE","MAP","TGT","WELCOME_END","START","TICK","GUNTICK","RESULT","DTGT","IMPACT","SUPPLY","CEASEFIRE","PING","PAUSE","RESUME","TXT","EVT","SUMMARY","END","ERR","BOGUS"])
    keys=["self_name","enemy_name","self_rows","self_cols","enemy_rows","enemy_cols","tick_ms","strategy","accuracy","reaction_ms","jitter_ms","gun_seed","replenish_every","replenish_amount","active","alive_targets","alive_cost","lost_cost","initial_targets","initial_cost","ammo_left","last_resupply","rng_state","sector_pos","shots_fired","area_every"]
    if c=="CFG": return f"CFG {random.choice(keys)} {random.choice(NUM+['random','center','sector','Имя'])} {n()}"
    if c=="STATE": return f"STATE {random.choice(keys)} {n()}"
    if c=="MAP": return f"MAP {random.choice('AB')} {n()} {''.join(random.choice('T.x?') for _ in range(random.randint(0,40)))}"
    if c=="END": return f"END {n()} {n()}"
    if c=="PING": return "PING"
    args=" ".join(random.choice(NUM+["R","H","ok","hit","miss-accuracy","late","x"]) for _ in range(random.randint(0,13)))
    return f"{c} {args}".rstrip()
def send(cl,seq,lines):
    payload=("\n".join(lines)+"\n").encode()[:1400]
    if not payload.endswith(b"\n"): payload=payload[:-1]+b"\n"
    s.sendto(HDR.pack(MAGIC,DATA,len(payload),0xABCD1234,seq,0,0)+payload,cl)
data,cl=s.recvfrom(65535)          # HELLO клиента
seq=0; end=time.time()+dur
preamble=[["WELCOME side-A 2","CFG self_name Alpha","CFG enemy_name Beta","CFG self_rows 3","CFG self_cols 3","CFG enemy_rows 4","CFG enemy_cols 4","CFG strategy random","CFG accuracy 50","CFG gun_seed 5","STATE active 1","MAP A 0 T..","WELCOME_END 0 0"],[]]
pre=random.choice(preamble)
if pre: send(cl,seq,pre); seq+=1
while time.time()<end:
    send(cl,seq,[line() for _ in range(random.randint(1,8))]); seq+=1
    if random.random()<0.3: time.sleep(0.002)
    s.settimeout(0.001)
    try:
        while True: s.recvfrom(65535)
    except Exception: pass
time.sleep(0.2)
