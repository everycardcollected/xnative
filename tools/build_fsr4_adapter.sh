#!/bin/sh
# Build from a local fsr4-native-macos v4.7 release. Never edit the source or
# prepare graphs. Only the pinned headers in the private build tree are patched.
set -eu
root=$(cd "$1" && pwd -P)
out=$2
tmp=$(mktemp -d "$(dirname "$out")/.fsr4.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
python3 - "$root" "$tmp" <<'PY'
from hashlib import sha256
from pathlib import Path
import json
import sys

root, dest = map(Path, sys.argv[1:])
pins = """
6a593ab8e3da11ab02736bb1e97c6a10cf300de3b21cf89f50f48b84d00d4918  src/fsr41x/fsr411_runtime.h
787f2b975acea31e621baae4511260fb0ba49a96d68c982a4eea1798c98ad83a  src/fsr41x/fsr412_session.inc
256948b7ed3c70b169bf1450cd8a0fa81c18a1c338a5e3a4cbd381bc54c18c3f  src/fsr41x/shaders/fsr411_mpp.metal
fc5cfe7ead42348be7ad9950c6c3b3f43799667b650d0d7dd201358a1ec73286  src/fsr41x/shaders/fsr411_simd.metal
afda6b32cd4f3f02ce7d84084e31a46b7a121c4d8191c1c979e1bc08beb3b436  src/fsr41x/shaders/fsr411_helpers.metal
3fb3e926bcc20011dcdc89241b67e6fd26b52ca60a4cb2dc5b148cd24d3b7dba  src/fsr41x/fsr411_mpp_policy.h
53241ebc19cd92a46695dbdc63fa130965748bc52d8e8ba51f673de6aa665060  src/fsr41x/fsr411_model.h
2e345c14d57bca459416381d08088960e6bad5139967e0384631ba8e25cfb77f  src/fsr41x/fsr412_neural_tile.h
f51116885af716a39f46216e8c5512b16613736a36c25098f2c760f3db26fc0b  src/fsr41x/fsr41x_reduced_grid.h
867f733a9f60cf565bdda7e6edeb05c7d569bb80069b583994a5e766c0882f33  src/fsr41x/fsr411_simd_weights.h
771f8806e4cbfc2edeb2df0123f8448ce22692b19a159ccf9c7f89ff0adf93c7  src/fsr41x/fsr411_scratch_layout.h
486daef1dc04f9ec801279b742f20f2a20ece17c98025b588a78d6fc6097466e  src/common/fsr4_input.h
83865571ce5630f98485b5541528617fb64f2398cf4ad4e251f62ad3de689a85  src/common/fsr4_log.h
7f403c1291415d15b443003ddb89514c9db2ed2d18346d668325f0339c5af19b  src/fsr41x/shaders/fsr41x_reduced_grid.metal
"""
for line in pins.strip().splitlines():
    digest, name = line.split()
    data = (root / name).read_bytes()
    if sha256(data).hexdigest() != digest:
        sys.exit(f"FSR4 v4.7 source hash mismatch for {name}")
    if name.endswith((".h", ".inc")):
        (dest / Path(name).name).write_bytes(data)
(dest / "fsr4_path.h").write_text("#define XN_FSR4_ROOT " + json.dumps(str(root)) + "\n")

path = dest / "fsr411_runtime.h"
src = path.read_text()
begin = src.index("    bool run(NSArray<NSString *> *args,")
end = src.index("    NSDictionary *json(", begin)
src = src[:begin] + """    bool run(NSArray<NSString *> *, std::string &error) {
        error = "FSR4 requires a precompiled graph";
        return false;
    }
""" + src[end:]
if "NSTask" in src or "executableURL" in src:
    sys.exit("unexpected FSR4 process launcher")

# Sanitize HDR before exposure reduction, using the runtime's tracked region
# copy and barrier. Bit tests remain valid under Metal fast math.
kernel = """
kernel void xn_color(texture2d<float, access::read> src [[texture(0)]],
                     texture2d<float, access::write> dst [[texture(1)]],
                     constant Region &r [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    if (any(p >= r.source.zw)) return;
    uint4 bits = as_type<uint4>(src.read(p + r.source.xy));
    bool4 finite = (bits & 0x7f800000u) != 0x7f800000u;
    dst.write(as_type<float4>(select(uint4(0), bits, finite)), p + r.destination.xy);
}
"""
def replace(old, new):
    global src
    if src.count(old) != 1:
        sys.exit("unexpected FSR4 header layout")
    src = src.replace(old, new)

# Expose only session preparation in the pinned, private adapter copy.
# The title uses the same loader and cache on first encode.
replace("class Runtime {\npublic:", """class Runtime {
public:
    bool xnWarm(int tier, const Fsr4InputPrepared &input, const Options &options,
                bool reduced, std::string &error);""")
replace("if (!ensure_targets(view,", "p.copyMask |= FSR4_INPUT_COPY_COLOR;\n        if (!ensure_targets(view,")
replace("fit(v.colorCopy,MTLPixelFormatRGBA32Float,", "fit(v.colorCopy,f.color.pixelFormat == MTLPixelFormatRGBA16Float ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA32Float,")
replace('"fsr411_copy","fsr411_copy_depth",', '"fsr411_copy","xn_color","fsr411_copy_depth",')
replace('depth?"fsr411_copy_depth":"fsr411_copy"', 'depth?"fsr411_copy_depth":tag=="copyColor"?"xn_color":"fsr411_copy"')
compile_opts = "MTLCompileOptions *co=[MTLCompileOptions new]; co.languageVersion=MTLLanguageVersion2_3;"
replace(compile_opts, 'source = [source stringByAppendingString:@R"msl(' + kernel + ')msl"];\n        ' + compile_opts)
path.write_text(src)
PY
clang++ -arch arm64 -mmacosx-version-min=26.4 -std=c++17 -fobjc-arc -O2 \
    -Wall -Wextra -Werror -Iinclude -isystem "$tmp" -c src/exec/exec_fsr4.mm -o "$tmp/adapter.o"
mv "$tmp/adapter.o" "$out"
