# tour.sh <build> [flat] [VAR=..]: starts the shader tour in this copy and leaves the game at the map
cd /c/gt7-collect/tour; b=$1; shift; V=1; . ../nohmd.sh; export FAKEHMD_HZ=90; . ./uenv.sh; trap - EXIT
[ "$1" = flat ] && { V=0; export SHADGT_VR=0 SHADGT_VR_FOCUS=0 SHADGT_BINDLESS=0; shift; }
echo > vrtest/words
env RYGT_WHEEL_DRY=1 "$@" python maponly.py C:/gt7-collect/$b.prx $V
