# race.sh <id> <region> <moves> <layout> <time> <build> [VAR=..]: a plain race for speed, WAIT secs (60); AT=<words at the end>
cd /c/gt7-collect/tour; if [ "$HMD" = real ]; then unset XR_RUNTIME_JSON FAKEHMD_HZ; else . ../nohmd.sh; export FAKEHMD_HZ=90; fi; id=$1; r=$2; to=$3; lay=$4; t=$5; q=$6; shift 6

# the car's tires: a save with snow or dirt tires for the tracks that ask for them (then no other player's car)
case "$r $to $lay" in "0 1 "*) want=snow;; "0 3 "*|"0 12 "*|"1 14 "*|"1 13 3") want=dirt;; *) want=own;; esac; now=$(cat save.now 2>/dev/null || echo own)
if [ $want != $now ]; then [ $now = own ] && { rm -rf save-own; cp -r ab/user/savedata save-own; }; [ -d save-$want ] && { rm -rf ab/user/savedata; cp -r save-$want ab/user/savedata; echo $want > save.now; }; fi
[ $want = own ] || set -- "$@" SHADGT_PLAYER_CAR=0
. ./uenv.sh; echo "autodrive $WORDS" > vrtest/words; sed -i "s/\"race\": true/\"race\": false/" drive.json
env $G SHADGT_ASYNC_BUILD_IDLE_S=0 $([ "$HMD" = flat ] && echo SHADGT_VR=0 SHADGT_VR_FOCUS=0 SHADGT_BINDLESS=0) RYGT_WHEEL_DRY=1 SHADGT_VR_TRAIL=1 GO_SLOW=2 TRACK=any$r ${to:+TO=$to} LAYOUT=$lay TIME=$t SHADGT_PREWARM=1 SHADGT_VR_DEV_ALL_TRACKS=1 "$@" timeout 330 python go.py C:/gt7-collect/$q.prx $([ "$HMD" = flat ] && echo 0 || echo 1) > go.out 2>go.err
L=$(python -c "import json;print(json.load(open('drive.json'))['log'].replace(chr(92),'/'))")
grep -q '"race": true' drive.json || { echo "$id NO RACE: $(tail -2 go.out | tr '\n' ' ')"; cp $L/err.txt sweep/$id.err; python drive.py stop >/dev/null 2>&1; exit 0; }
nvidia-smi --query-gpu=utilization.gpu,power.draw,memory.used --format=csv,noheader,nounits -lms 1000 > sweep/$id.gpu & N=$!
nvidia-smi --query-gpu=clocks.gr,clocks.mem,temperature.gpu,clocks_event_reasons.active,pcie.link.gen.current,pcie.link.width.current --format=csv,noheader,nounits -lms 1000 > sweep/$id.clk & N="$N $!"
[ -n "$OTHERS" ] && (for k in 1 2 3; do sleep 22; echo "== $k"; pwsh -NoProfile -File gpuothers.ps1; done > sweep/$id.oth 2>&1) &
for ((k=0; k<${WAIT:-60}; k+=2)); do sleep 2; [ "$WORDS" = carsweep ] && [ $k -gt 14 ] && { grep -aq "the player.s lap: 2" $L/err.txt || grep -a "GAME-006" $L/err.txt | tail -1 | grep -q "race not running"; } && { for ((d=0; d<30; d++)); do sleep 2; [ $d -gt 1 ] && grep -a "shaders in each second" $L/err.txt | tail -1 | sed 's/.*left out: //' | awk '{for(i=NF-2;i<=NF;i++){split($i,a,"/"); if(a[1]+0>0) exit 1}}' && break; done; break; }; done; kill $N; [ -n "$AT" ] && { echo "autodrive $AT" > vrtest/words; sleep 4; }
cp $L/err.txt sweep/$id.err; python drive.py stop >/dev/null 2>&1; python sweepsum.py $id
grep -a "pictures in each second" sweep/$id.err | sed 's/.*second://' | tr '\n' '|'; echo
