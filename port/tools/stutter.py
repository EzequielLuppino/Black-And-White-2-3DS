#!/usr/bin/env python3
# stutter.py log.txt...: a walk's frame times in the field (debug builds' [frametime] lines, else [cadence]):
# the 3D pictures' spacing (median, 95%, 99%, the stutters: 4+ V-blanks apart) and the game's frame times.
import re,sys
# stutter.py log...: the field's frame times over a walk (windows with a scene every other frame and the geometry busy)
VB=1000/59.83
def pct(h,edges,q):
    tot=sum(h); 
    if not tot: return float('nan')
    acc=0
    for c,e in zip(h,edges):
        acc+=c
        if acc>=q*tot: return e
    return edges[-1]
for f in sys.argv[1:]:
    L=open(f,errors='replace').read().split('\n')
    cur={};g=[0]*26;c=[0]*13;cc=[0]*6;fine=False;T=0;n=0;sh=[0]*13;shown=False
    for l in L:
        # (a scripted walk's measuring ends with its playback: PORT_PAD_PLAY_ONCE)
        if l.startswith('[debug] pad playback done'): break
        m=re.match(r"\[perf\] 60 frames in ([\d.]+) ms.*worker ([\d.]+)/[\d.]+ ms busy, (\d+) scenes",l)
        if m: cur=dict(wall=float(m.group(1)),worker=float(m.group(2)),sc=int(m.group(3))); continue
        field=cur and 25<=cur['sc']<=36 and cur['worker']>6
        m=re.match(r"\[cadence\] .*0: (\d+), 1: (\d+), 2: (\d+), 3: (\d+), 4: (\d+), 5\+: (\d+)",l)
        if m and field:
            for k,x in enumerate(m.groups()): cc[k]+=int(x)
            T+=cur['wall']; n+=1
        m=re.match(r"\[shown\] 3D pictures shown by V-blanks apart 0-12\+:((?: \d+){13})",l)
        if m and field:
            shown=True
            for k,x in enumerate(m.group(1).split()): sh[k]+=int(x)
        m=re.match(r"\[frametime\] 3D pictures by V-blanks apart 0-12\+:((?: \d+){13}); game frames by 4 ms 0-100\+:((?: \d+){26})",l)
        if m and field:
            fine=True
            for k,x in enumerate(m.group(1).split()): c[k]+=int(x)
            for k,x in enumerate(m.group(2).split()): g[k]+=int(x)
    print(f, "(%.0f s of field)"%(T/1000))
    if not T:
        print("  no field windows"); continue
    if fine:
        e3=[k*VB for k in range(13)]
        st=sum(c[4:]); tot=sum(c)
        print("  3D picture to picture: median %.0f ms, 95%% %.0f, 99%% %.0f, worst %s; stutters (4+ V-blanks, 67 ms+): %d = %.1f a second, %.1f%% of pictures"%(
            pct(c,e3,.5),pct(c,e3,.95),pct(c,e3,.99),("%d+ V-blanks"%max(k for k in range(13) if c[k])) if tot else '-',st,st/(T/1000),100*st/max(tot,1)))
        eg=[4*(k+1) for k in range(26)]
        print("  game frames: median %d ms, 95%% %d, 99%% %d; over 33 ms: %.1f%%, over 50 ms: %.1f%%"%(pct(g,eg,.5),pct(g,eg,.95),pct(g,eg,.99),100*sum(g[9:])/max(sum(g),1),100*sum(g[13:])/max(sum(g),1)))
        if shown and sum(sh):
            # (the pictures as shown: frame_cap's even spacing is what this measures)
            tot=sum(sh); st=sum(sh[4:]); mean=sum(k*x for k,x in enumerate(sh))/tot
            sd=(sum(x*(k-mean)**2 for k,x in enumerate(sh))/tot)**0.5
            print("  3D pictures shown: median %d V-blanks, spread (SD) %.2f V-blanks, %.1f a second; stutters (4+): %d = %.1f a second, %.1f%%; at 1/2/3 apart: %.0f%% %.0f%% %.0f%%"%(
                pct(sh,list(range(13)),.5),sd,tot/(T/1000),st,st/(T/1000),100*st/tot,100*sh[1]/tot,100*sh[2]/tot,100*sh[3]/tot))
    else:
        st=cc[4]+cc[5]; tot=sum(cc)
        print("  (no [frametime]: the coarse [cadence]) stutters (4+ V-blanks): %d = %.1f a second, %.1f%% of pictures"%(st,st/(T/1000),100*st/max(tot,1)))
