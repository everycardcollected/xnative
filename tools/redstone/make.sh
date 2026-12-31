#!/bin/zsh
# Makes data/redstone/live, what src/exec/exec_redstone.m loads: AMD's frame generation network (FSR "Redstone") as Metal for this chip.
# usage: tools/redstone/make.sh [ref|fast]   ref: the plain form of the matrix steps, to check the fast one against; goes to data/redstone/live-ref
# Needs data/redstone/amd/amd_fidelityfx_framegeneration_vk.dll of the FidelityFX SDK v2.4.0 (Kits/FidelityFX/signedbin, github.com/GPUOpen-LibrariesAndSDKs), which
# AMD's licence lists under the free (MIT) terms; keep its docs/license.md beside it. Also spirv-dis, spirv-as and spirv-cross (brew install spirv-tools spirv-cross).
set -eu
T=${0:A:h}; R=${XNATIVE_REDSTONE:-${T:h:h}/data/redstone}; KIND=${1:-fast}
DLL=$R/amd/amd_fidelityfx_framegeneration_vk.dll
[[ $(shasum -a 256 $DLL | cut -d' ' -f1) == $(<$T/dll.sha256) ]] || { echo "not the file of SDK v2.4.0: $DLL"; exit 1 }
W=$R/work; LIVE=$R/live; [[ $KIND == ref ]] && LIVE=$R/live-ref
mkdir -p $W $LIVE.new; cd $W
if [[ ! -f done-text ]]; then
  rm -rf vk low msl; mkdir -p vk low msl
  python3 -I $T/extract.py $DLL vk
  python3 -I $T/pick.py vk picked   # the 191 steps, by name
  while read name file; do
    if python3 -I $T/lower.py picked/$name.txt low/$name.txt; then
      spirv-as --target-env spv1.5 --preserve-numeric-ids low/$name.txt -o low/$name.spv
      spirv-cross low/$name.spv --msl --msl-version 30200 --msl-decoration-binding > low/$name.metal
    else spirv-cross $file --msl --msl-version 30200 --msl-decoration-binding > msl/$name.metal; fi
  done < picked/list.txt
  touch done-text
fi
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode-27.1.0.app/Contents/Developer}
rm -rf $KIND; python3 -I $T/to_msl.py . $KIND matrix_$KIND.h
[[ $(ls $KIND/*.metal | wc -l) -eq 191 ]] || { echo "not all 191 steps"; exit 1 }
FORM=0nbdpsvk   # layers.py names the letters
if [[ $KIND != ref ]]; then rm -rf plain$KIND; cp -R $KIND plain$KIND; python3 -I $T/layers.py $KIND $FORM; fi   # the slow layers as compact programs of our own; AMD's text stays in plain$KIND for plan.py
cp $T/redstone_move.metal $KIND/
[[ $KIND == ref ]] || cp $T/layout.metal $KIND/
ls $KIND/*.metal | sed 's/\.metal$//' | xargs -P 4 -I{} xcrun metal -std=metal4.1 -O2 -w -c {}.metal -o {}.air
xcrun metallib $KIND/*.air -o $LIVE.new/redstone.metallib
xcrun metal -std=metal4.1 -O2 -o $LIVE.new/redstone_small.metallib $T/redstone_small.metal   # the last step for a network smaller than the picture
clang -arch x86_64 -O1 -Wall -o amd_tables $T/amd_tables.c
S=(1280x720 1600x900 1920x1080 2560x1440 3200x1800 3840x2160)
./amd_tables $DLL $LIVE.new $S
python3 -I $T/pick.py --tables picked $LIVE.new
rm -f $LIVE.new/redstone.plan; [[ $KIND == ref ]] || python3 -I $T/plan.py plain$KIND $KIND $FORM $LIVE.new $LIVE.new/*0.bin   # which steps run, in which order
cp $R/amd/license.md $LIVE.new/
rm -rf $LIVE.old; [[ -d $LIVE ]] && mv $LIVE $LIVE.old; mv $LIVE.new $LIVE; rm -rf $LIVE.old
/bin/ls -l $LIVE
