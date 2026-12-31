"""heavy_row.py HASH...: the first four fields of a row of include/xn_heavy.h for these shaders (first digits are enough), from the game's code in runs/ideas/shader/blobs."""
import glob, hashlib, os, struct, sys
R = os.environ.get('XNATIVE_ROOT') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))); R = R.split('/.worktrees/')[0]
STAGE = {'c': 'COMPUTE', 'g': 'MESH', 'v': 'VERTEX', 'p': 'PIXEL'}
def gfx_hash(b):   # gfx_device.c gfxHash
    M = (1 << 64) - 1; h = 0xcbf29ce484222325; n = len(b) // 8 * 8
    for i in range(0, n, 8): h = ((h ^ struct.unpack_from('<Q', b, i)[0]) * 0x100000001b3) & M; h ^= h >> 29
    for c in b[n:]: h = ((h ^ c) * 0x100000001b3) & M
    return h
for a in sys.argv[1:]:
    for f in sorted(glob.glob(f'{R}/runs/ideas/shader/blobs/{a}*.bin')):
        b = open(f, 'rb').read(); name = os.path.basename(f); h = gfx_hash(b)
        if '%016x' % h != name[:16]: print(name, 'is not the code its name says'); continue
        print('  {0x%016xull, 0x%sull, %d, SHADER_STAGE_%s, 1, SHADER_OPT_..., 0, "why", "check"},' % (h, hashlib.sha256(b).hexdigest()[:16], len(b), STAGE[name.split('.')[1][0]]))
