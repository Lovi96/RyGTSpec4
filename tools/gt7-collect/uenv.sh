# uenv.sh (sourced): the settings of the player's copy as environment, paths with spaces included; and the telemetry ports held for this test
while IFS= read -r l; do case "$l" in SHADGT_*=*) export "$l";; esac; done < <(tr -d '\r' < "/c/gt7-collect/game/CUSA24769.RyGT.ini" | sed -n 's/^env=1|//p')
G=""; export RYGT_WHEEL_DRY=1
netstat -ano -p UDP | grep -qE ':33739 ' || { python /c/gt7-collect/portguard.py 900 > /c/gt7-collect/portguard.out 2>&1 & GUARD=$!; trap 'kill $GUARD 2>/dev/null' EXIT; sleep 1.5; }
# no game without both ports held by a python of ours
for p in 33739 33741; do
  o=$(netstat -ano -p UDP | awk -v p=":$p" '$2 ~ p"$" {print $NF; exit}' | tr -d '\r'); MSYS_NO_PATHCONV=1 tasklist /FI "PID eq ${o:-0}" 2>/dev/null | grep -qi python || { echo "telemetry port $p is not held: no test (belt tensioner)"; exit 1; }
done
