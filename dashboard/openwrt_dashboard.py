#!/usr/bin/env python3
import subprocess, json, re, time, os, sys, collections
from datetime import datetime
from PIL import Image, ImageDraw, ImageFont

ROUTER=os.environ.get('OPENWRT_HOST','192.0.2.1')
PW=os.environ.get('OPENWRT_PASS','')
SCRIPT_DIR=os.path.dirname(os.path.abspath(__file__))
WWW_DIR=os.environ.get('DASHBOARD_WWW_DIR',SCRIPT_DIR)
OUT=os.path.join(WWW_DIR,'frame.png')
RAW=os.path.join(WWW_DIR,'frame.raw')
KINDLE_MAC=os.environ.get('KINDLE_MAC','').lower()
MWAN_EXCLUDE=set(x for x in os.environ.get('MWAN_EXCLUDE','').split(',') if x)
FONT_DIR='/usr/share/fonts/truetype/dejavu/'
def F(name,size): return ImageFont.truetype(FONT_DIR+name,size)
f_title=F('DejaVuSans-Bold.ttf',32)
f_clock=F('DejaVuSans-Bold.ttf',30)
f_h=F('DejaVuSans-Bold.ttf',17)
f_b=F('DejaVuSans.ttf',17)
f_bb=F('DejaVuSans-Bold.ttf',19)
f_n=F('DejaVuSans-Bold.ttf',25)
f_s=F('DejaVuSans.ttf',13)
f_m=F('DejaVuSansMono.ttf',14)
f_mb=F('DejaVuSansMono-Bold.ttf',15)
f_smallb=F('DejaVuSans-Bold.ttf',12)

SSH_OPTS=['-o','StrictHostKeyChecking=no','-o','UserKnownHostsFile=/dev/null',
 '-o','HostKeyAlgorithms=+ssh-rsa','-o','KexAlgorithms=+diffie-hellman-group1-sha1',
 '-o','Ciphers=+aes128-cbc,3des-cbc','-o','ConnectTimeout=6','-o','LogLevel=ERROR']

REMOTE = r'''
echo @@@SYS
ubus call system info
echo @@@BOARD
ubus call system board
echo @@@IFACE
ubus call network.interface dump
echo @@@MWAN
mwan3 status 2>/dev/null
echo @@@NETDEV
cat /proc/net/dev
echo @@@LEASES
cat /tmp/dhcp.leases 2>/dev/null
echo @@@CONN
cat /proc/sys/net/netfilter/nf_conntrack_count 2>/dev/null
cat /proc/sys/net/netfilter/nf_conntrack_max 2>/dev/null
echo @@@THERMAL
cat /sys/class/thermal/thermal_zone0/temp 2>/dev/null
echo @@@WIFI
for d in $(iw dev | awk '/Interface/{print $2}'); do s=$(iw dev $d station dump 2>/dev/null | grep -c '^Station'); echo "$d $s"; done
iw dev phy0-ap0 info 2>/dev/null | head -8
'''

def collect():
    cmd=['sshpass','-p',PW,'ssh']+SSH_OPTS+['root@'+ROUTER, REMOTE]
    r=subprocess.run(cmd,capture_output=True,text=True,timeout=15)
    out=r.stdout
    parts={}
    cur=None; buf=[]
    for line in out.splitlines():
        if line.startswith('@@@'):
            if cur: parts[cur]='\n'.join(buf)
            cur=line[3:].strip(); buf=[]
        else:
            buf.append(line)
    if cur: parts[cur]='\n'.join(buf)
    if r.returncode!=0 and not parts.get('SYS'):
        raise RuntimeError('ssh rc=%s err=%s'%(r.returncode,r.stderr[-200:]))
    return parts

def fmt_uptime(sec):
    sec=int(sec)
    d,sec=divmod(sec,86400); h,sec=divmod(sec,3600); m,sec=divmod(sec,60)
    if d: return f"{d}d {h:02d}:{m:02d}"
    return f"{h:02d}:{m:02d}:{sec:02d}"

def human_rate(v):
    if v>=1e9: return f"{v/1e9:.2f}G"
    if v>=1e6: return f"{v/1e6:.2f}M"
    if v>=1e3: return f"{v/1e3:.0f}K"
    return f"{v:.0f}B"
def fmt_bits(bytes_per_sec):
    bits=bytes_per_sec*8
    if bits>=1e6: return f"{bits/1e6:.2f} Mbps"
    if bits>=1e3: return f"{bits/1e3:.0f} Kbps"
    return f"{bits:.0f} bps"

def parse(parts):
    sysi=json.loads(parts.get('SYS','{}') or '{}')
    board=json.loads(parts.get('BOARD','{}') or '{}')
    try: ifdump=json.loads(parts.get('IFACE','{}') or '{}')
    except Exception: ifdump={'interface':[]}
    fail=[]
    mwan={}
    policies={}
    sec=None; curpol=None
    for line in parts.get('MWAN','').splitlines():
        m=re.match(r'\s*interface (\S+) is (online|offline)',line)
        if m: mwan[m.group(1)]=m.group(2); continue
        if 'Current ipv4 policies:' in line: sec='v4'; continue
        if 'Current ipv6 policies:' in line: sec='v6'; continue
        if sec=='v4':
            if line and not line.startswith(' ') and line.endswith(':'):
                curpol=line[:-1]; policies[curpol]=[]
            elif line.startswith(' ') and '(' in line and curpol:
                policies[curpol].append(line.strip())
    ifs=[]
    for i in ifdump.get('interface',[]):
        v4=''
        if i.get('ipv4-address'):
            a=i['ipv4-address'][0]; v4=f"{a.get('address','')}/{a.get('mask','')}"
        ifs.append(dict(name=i.get('interface'),up=bool(i.get('up')),dev=i.get('l3_device'),proto=i.get('proto'),v4=v4,uptime=i.get('uptime') or 0))
    ifmap={i['name']:i for i in ifs}
    netdev={}
    for line in parts.get('NETDEV','').splitlines():
        if ':' not in line: continue
        name,rest=line.split(':',1); name=name.strip()
        nums=rest.split()
        if len(nums)>=16:
            try: netdev[name]=(int(nums[0]),int(nums[8]))
            except: pass
    leases=[]
    for line in parts.get('LEASES','').splitlines():
        p=line.split()
        if len(p)>=4: leases.append(dict(exp=p[0],mac=p[1],ip=p[2],host=p[3]))
    con=parts.get('CONN','').split()
    ct=(int(con[0]) if len(con)>0 and con[0].isdigit() else 0, int(con[1]) if len(con)>1 and con[1].isdigit() else 0)
    try: temp=float(parts.get('THERMAL','').strip().split()[0])/1000.0
    except: temp=None
    wifi={}
    ap_ssid=''; ap_ch=None
    for line in parts.get('WIFI','').splitlines():
        p=line.split()
        if len(p)==2 and p[1].isdigit(): wifi[p[0]]=int(p[1])
        if line.strip().startswith('ssid '): ap_ssid=line.split(None,1)[1]
        m=re.search(r'channel (\d+)',line)
        if m and ap_ch is None: ap_ch=int(m.group(1))
    return dict(sys=sysi,board=board,ifs=ifs,ifmap=ifmap,mwan=mwan,policies=policies,netdev=netdev,
                leases=leases,ct=ct,temp=temp,wifi=wifi,ap_ssid=ap_ssid,ap_ch=ap_ch,ts=time.time())

# ordered mwan interfaces
ORDER=[x for x in os.environ.get('MWAN_INTERFACES','wan,wan2').split(',') if x]

def render(d, rates, agg, history, err=None):
    W,H=600,800
    im=Image.new('L',(W,H),255); g=ImageDraw.Draw(im)
    now=datetime.now()
    # header
    g.text((22,12),"OpenWrt Gateway",font=f_title,fill=0)
    clock=now.strftime('%H:%M'); ds=now.strftime('%a %d %b')
    tw=g.textlength(clock,font=f_clock); g.text((578-tw,12),clock,font=f_clock,fill=0)
    dw=g.textlength(ds,font=f_s); g.text((578-dw,48),ds,font=f_s,fill=60)
    model=d['board'].get('model','') if d else ''
    g.text((22,52),f"{ROUTER}  ·  {model}",font=f_b,fill=0)
    rel=(d['board'].get('release',{}) if d else {})
    kver=d['board'].get('kernel','') if d else ''
    g.text((22,78),f"OpenWrt {rel.get('version','?')} {rel.get('revision','')[:18]} · kernel {kver}",font=f_s,fill=60)
    g.line([22,100,578,100],fill=0,width=2)
    if err:
        g.text((40,360),"ROUTER ERROR",font=f_n,fill=0)
        g.text((40,400),err[:60],font=f_b,fill=0)
        out=im; return im
    sysi=d['sys']; mem=sysi.get('memory',{}); root=sysi.get('root',{})
    load=[x/65536.0 for x in sysi.get('load',[0,0,0])]
    up=sysi.get('uptime',0)
    # SYSTEM card
    g.rectangle([22,112,578,286],outline=0,width=2)
    g.text((32,118),"SYSTEM",font=f_h,fill=0)
    # uptime
    g.text((32,148),"UPTIME",font=f_smallb,fill=80)
    g.text((32,164),fmt_uptime(up),font=f_n,fill=0)
    # load
    g.text((204,148),"LOAD 1/5/15",font=f_smallb,fill=80)
    g.text((204,166),f"{load[0]:.2f}  {load[1]:.2f}  {load[2]:.2f}",font=f_mb,fill=0)
    # temp
    g.text((438,148),"CPU TEMP",font=f_smallb,fill=80)
    g.text((438,164),(f"{d['temp']:.1f}°C" if d['temp'] is not None else "n/a"),font=f_n,fill=0)
    # mem bar
    mt=mem.get('total',1); mav=mem.get('available',0); mused=mt-mav
    mfrac=max(0,min(1,mused/mt if mt else 0))
    g.text((32,202),f"MEMORY  {mused/1048576:.0f} / {mt/1048576:.0f} MB   {mfrac*100:.0f}%",font=f_smallb,fill=60)
    g.rectangle([32,220,568,238],outline=0,width=1)
    g.rectangle([33,221,32+int(534*mfrac),237],fill=90)
    # rootfs/tmp bar
    rt=root.get('total',1); ru=root.get('used',0); rfrac=max(0,min(1,ru/rt if rt else 0))
    tmp=sysi.get('tmp',{}); tt=tmp.get('total',1); tu=tmp.get('used',0)
    g.text((32,244),f"ROOTFS  {ru/1024:.1f} / {rt/1024:.1f} MB   {rfrac*100:.0f}%    TMP {tu/1024:.0f}/{tt/1024:.0f} MB",font=f_smallb,fill=60)
    g.rectangle([32,260,568,272],outline=0,width=1)
    g.rectangle([33,261,32+int(534*rfrac),271],fill=90)
    # UPLINKS card
    g.rectangle([22,294,578,560],outline=0,width=2)
    g.text((32,300),"UPLINKS  ·  mwan3",font=f_h,fill=0)
    lb=d['policies'].get('load_balancing',[])
    pol_txt='policy load_balancing: '+(' · '.join(x.split(' (')[0] for x in lb) if lb else 'n/a')
    g.text((32,321),pol_txt,font=f_s,fill=70)
    y=340
    for name in ORDER:
        ifm=d['ifmap'].get(name,{})
        st=d['mwan'].get(name)
        if st is None: st='online' if ifm.get('up') else 'offline'
        online=(st=='online')
        # chip
        if online:
            g.rectangle([32,y,74,y+21],fill=0)
            tw=g.textlength('UP',font=f_smallb); g.text((53-tw/2,y+3),'UP',font=f_smallb,fill=255)
        else:
            g.rectangle([32,y,74,y+21],outline=0,width=2)
            tw=g.textlength('OFF',font=f_smallb); g.text((53-tw/2,y+3),'OFF',font=f_smallb,fill=0)
        g.text((84,y-3),name,font=f_bb,fill=0)
        dev=ifm.get('dev') or ''; proto=ifm.get('proto') or ''
        v4=ifm.get('v4') or ''
        sub=(v4+'  ·  '+str(dev)+' '+str(proto)).strip(' ·')
        if not v4: sub=f"{proto}  ·  {dev}"
        g.text((84,y+16),sub,font=f_s,fill=60)
        # rates for this interface
        rr=rates.get(name,(0,0))
        g.text((388,y-2),f"↓ {human_rate(rr[0])}B/s",font=f_m,fill=0)
        g.text((388,y+14),f"↑ {human_rate(rr[1])}B/s",font=f_m,fill=0)
        up_s=fmt_uptime(ifm.get('uptime',0))
        uw=g.textlength(up_s,font=f_s)
        g.text((568-uw,y+3),up_s,font=f_s,fill=60)
        y+=35
    # TRAFFIC & CLIENTS card
    g.rectangle([22,572,578,762],outline=0,width=2)
    g.text((32,578),"TRAFFIC & CLIENTS",font=f_h,fill=0)
    dr,ur=agg
    g.text((32,602),"↓ DOWN",font=f_smallb,fill=70)
    g.text((32,618),fmt_bits(dr),font=f_n,fill=0)
    g.text((300,602),"↑ UP",font=f_smallb,fill=70)
    g.text((300,618),fmt_bits(ur),font=f_n,fill=0)
    ct,mx=d['ct']; leases=d['leases']
    ap_sta=sum(v for k,v in d['wifi'].items() if '-ap' in k)
    kindle=[l for l in leases if KINDLE_MAC and l['mac'].lower()==KINDLE_MAC]
    ki=kindle[0]['ip'] if kindle else '?'
    info=f"conntrack {ct}/{mx}  ·  DHCP {len(leases)}  ·  AP stations {ap_sta}  ·  Kindle {ki}"
    g.text((32,658),info,font=f_s,fill=40)
    # sparkline box
    bx0,by0,bx1,by1=32,678,568,734
    g.rectangle([bx0,by0,bx1,by1],outline=120,width=1)
    if len(history)>=2:
        mxv=max([max(x[0],x[1]) for x in history]+[1000.0])
        n=len(history)
        def plot(idx):
            pts=[]
            for k,(a,b) in enumerate(history):
                val=a if idx==0 else b
                x=bx0+int((bx1-bx0-4)*k/(max(1,n-1)))+2
                yy=by1-2-int((by1-by0-6)*(val/mxv))
                pts.append((x,yy))
            return pts
        for idx,col in ((0,0),(1,90)):
            pts=plot(idx)
            if len(pts)>1: g.line(pts,fill=col,width=2)
        g.text((bx0+4,by0+2),f"last {len(history)*5}s",font=f_s,fill=120)
        mxt=f"max {fmt_bits(mxv)}"
        mtw=g.textlength(mxt,font=f_s)
        g.text((bx1-mtw-4,by0+2),mxt,font=f_s,fill=120)
    g.text((32,740),f"updated {now.strftime('%H:%M:%S')}  ·  source {ROUTER} over SSH",font=f_s,fill=80)
    # footer
    g.line([22,774,578,774],fill=120,width=1)
    g.text((22,778),"Kindle WiFi Display  ·  e-ink 600x800",font=f_s,fill=80)
    fw=g.textlength("refresh 5s",font=f_s); g.text((578-fw,778),"refresh 5s",font=f_s,fill=80)
    return im

def save_atomic(im, path):
    tmp=path+'.tmp'
    im.save(tmp,format='PNG',optimize=True)
    os.replace(tmp,path)
    rtmp=RAW+'.tmp'
    with open(rtmp,'wb') as f:
        f.write(im.tobytes())
    os.replace(rtmp,RAW)

def main():
    once='--once' in sys.argv
    interval=5.0
    for a in sys.argv:
        if a.startswith('--interval='): interval=float(a.split('=',1)[1])
    prev_net={}; prev_t=None
    hist=collections.deque(maxlen=24)
    while True:
        t0=time.time()
        try:
            parts=collect()
            d=parse(parts)
        except Exception as e:
            im=render(None,{}, (0,0), hist, err=str(e))
            save_atomic(im,OUT)
            print('ERR',e,flush=True)
            if once: break
            time.sleep(interval); continue
        ts=d['ts']; dt=(ts-prev_t) if prev_t else 0
        rates={}; agg_rx=agg_tx=0.0
        for name in ORDER:
            ifm=d['ifmap'].get(name,{})
            dev=ifm.get('dev')
            cur=d['netdev'].get(dev) if dev else None
            rx=tx=0.0
            if cur and prev_net.get(name):
                if dt>0.2:
                    rx=max(0,cur[0]-prev_net[name][0])/dt
                    tx=max(0,cur[1]-prev_net[name][1])/dt
            rates[name]=(rx,tx)
            st=d['mwan'].get(name,'online' if ifm.get('up') else 'offline')
            if st=='online' and name not in MWAN_EXCLUDE:
                agg_rx+=rx; agg_tx+=tx
            if cur: prev_net[name]=cur
        prev_t=ts
        hist.append((agg_rx,agg_tx))
        im=render(d,rates,(agg_rx,agg_tx),hist)
        save_atomic(im,OUT)
        print(time.strftime('%H:%M:%S'),'rendered agg=%.0f/%.0f'%(agg_rx,agg_tx),flush=True)
        if once: break
        time.sleep(max(0.2,interval-(time.time()-t0)))
if __name__=='__main__':
    main()
