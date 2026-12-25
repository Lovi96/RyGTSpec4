# warm.sh <build> [flat]: starts the game once and waits until its shaders are built (title or map reached), up to 25 min
cd /c/gt7-collect/tour; . ../nohmd.sh; export FAKEHMD_HZ=90; . ./uenv.sh; V=1; [ "$2" = flat ] && { V=0; export SHADGT_VR=0 SHADGT_VR_FOCUS=0 SHADGT_BINDLESS=0; }
SHADGT_PREWARM=1 python drive.py start C:/gt7-collect/$1.prx $V; python - <<'P'
import sys,time,json
sys.argv=['drive.py','none']; exec(open('C:/gt7-collect/tour/go.py').read().split('class Lost')[0].replace("args = sys.argv[1:]","args = []"))
mine=None; t=time.time(); quiet=0
while time.time()-t<1500:
    time.sleep(5); keep=lambda i: i; i=grab()
    if i is None: 
        if time.time()-t>60: print('no window'); break
        continue
    s=i.resize((1280,720)).crop((515,636,765,652)).convert('L'); bright=sum(p>110 for p in s.getdata())
    quiet=0 if bright>60 else quiet+1 # the line "Compiling shaders" and its bar
    if quiet>=4 and time.time()-t>40: break
print('shaders ready after %d s'%(time.time()-t)); i and i.resize((1280,720)).save('C:/gt7-collect/tour/vrtest/warm.png')
P
python drive.py stop
