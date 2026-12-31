#!/bin/bash
# start.sh: shows the sign (which test runs); "auto": only if the user has not hidden it. A second one ends by itself at once.
W=$(cd "$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/.." && pwd); D=$W/runs/sign
if [ "$1" = auto ]; then [ -e $D/off ] && exit 0; else rm -f $D/off; fi
exec python3 -B -c 'import subprocess,sys; subprocess.Popen(sys.argv[2:],cwd=sys.argv[1],stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=open(sys.argv[1]+"/runs/sign/sign.log","a"),start_new_session=True)' $W $D/xn_sign $W
