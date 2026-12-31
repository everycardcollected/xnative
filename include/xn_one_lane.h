// xn_one_lane.h: mesh shaders that are translated with one console lane a thread (SHADER_OPT_QUAD_MESH and SHADER_OPT_MESH_FORMAT together; LEAN_ONE_LANE, dxil_emit.c).
// Their 128 lanes are 128 threads that ask only themselves. The usual form has 64 threads with two lanes each and asks the group before most branches: twice the code.
// The console's program may ask what the first lane has. Here a lane answers with its own value, which is the same thing where the value is the same in all lanes, and where a loop goes
// through different textures one after the other. The translator doesn't prove that a program does nothing else, so this is a list and not a rule. A program that looks at other lanes in any other way keeps the usual form.
// XNATIVE_ONE_LANE=2: not the list below but every mesh program for which the translator proves the form itself (SHADER_OPT_ALONE, src/gpuc/v2/alone2.c); the list of compute shaders as with 1.
// XNATIVE_ONE_LANE=1: on. Off by default: with a shader pack these shaders come from there.
#pragma once
#include <stdint.h>
#include <stdlib.h>
static const uint64_t kXnOneLane[] = {
  0x009483bcea71f75cull, 0x01154efa36f7c4bfull, 0x04bd0e44c463788eull, 0x063ec4e1671fd285ull, 0x06570d65e4b723e7ull, 0x07edb37f6547e9e7ull,
  0x08367c48f0bdb842ull, 0x08c5cffbdfe75504ull, 0x09b99e0121cdf8a5ull, 0x09e64238244eb54cull, 0x0aeb3142adb467baull, 0x0ba3b44c71a682bcull,
  0x0bb1c1aee350abdbull, 0x0c3798fa2b9c67b4ull, 0x0d1e66f8df8f6db1ull, 0x0d277f21de7b4aa9ull, 0x0d27a81e4e1a7ae5ull, 0x0f55c7b0682f196dull,
  0x0ff50c8beb6755b0ull, 0x1064fad341e381ebull, 0x11f4c2e622f76405ull, 0x1400b6df21b0517bull, 0x14c825544036a842ull, 0x14cbccd5d34a6a44ull,
  0x150d7dc29a58e38full, 0x172b9d369d3c13f9ull, 0x1730052e1b2adfaeull, 0x19be211a2bfb834full, 0x19e94bcdf3e54ecdull, 0x1a0da1831cdf4154ull,
  0x1a9d43d9d9cd4d35ull, 0x1ca26d8fad023960ull, 0x1e377d00ad08ce7eull, 0x1ed0e360a3cd7ad4ull, 0x1f5771d144a049a5ull, 0x1f7c4889e72c78a5ull,
  0x221730389153d204ull, 0x229b974ee5269d48ull, 0x23272f612f41a2faull, 0x24575e1dd328ade9ull, 0x24bfa0bc57c0016aull, 0x25589cbc5b803df1ull,
  0x261ac2b977f8146aull, 0x2634a617923ca9d0ull, 0x26e25538c75602e9ull, 0x27a150cd9abc50f3ull, 0x27a23ab395212497ull, 0x28503b90a3de0107ull,
  0x28c2274b002c91d5ull, 0x2b6829f981b1bc8cull, 0x2b9bcc980d8e6fa9ull, 0x2c460eddbfaa4c3full, 0x2c8ee6195de2f534ull, 0x2ceceac6babaf317ull,
  0x2e028e68e4dfba6eull, 0x30922f8d9b2486b6ull, 0x314b115efa9b51b8ull, 0x33be19da8153fb66ull, 0x34795a01bc5ec4e5ull, 0x352ea1c3832adc62ull,
  0x36e9d576b127960dull, 0x38ea669b870b4710ull, 0x3ace16af31cca28aull, 0x3b3d0d9209d3f302ull, 0x3c919d090a71a91full, 0x3d1748aedb184372ull,
  0x3d97236d73a4b31eull, 0x3dc7bf4e936611adull, 0x3e4b1ca881714c20ull, 0x43326c61e3f20349ull, 0x43c9070ac6aebcaeull, 0x446373b7a1e75266ull,
  0x44983285084b174cull, 0x44f3a4bf0808184dull, 0x45163dca6140fd89ull, 0x452255333f763da6ull, 0x453083897a31c86dull, 0x45593ea313f3f4a0ull,
  0x45d1737d88896bffull, 0x467906cd5004d583ull, 0x4693fffa48692e07ull, 0x46b8d8df9b623641ull, 0x472b68b43c77cab6ull, 0x48bb75a275d4ff1bull,
  0x49036b6a3eaab152ull, 0x4a8000e070b2d953ull, 0x4abc5a7119a7d513ull, 0x4b53389f606fc15full, 0x4bbb93ce322c0515ull, 0x4c0d48840f09fd69ull,
  0x4c9bf209389c29dfull, 0x4d14da4e2437e49aull, 0x4d2a2cb4b00ba167ull, 0x4d8b7d1c67d2fe91ull, 0x4e0e64fe302603f7ull, 0x4eeeea859b1a66e6ull,
  0x4f62a454a0203c01ull, 0x4fa2a503ca563660ull, 0x4fe5037d9f2b2613ull, 0x50a40e048c9e3acbull, 0x51585c4efab19390ull, 0x53841acca865dd72ull,
  0x5454feb6b65ec639ull, 0x55462e179c9d59a3ull, 0x554fdca297b47b06ull, 0x56657f18fe4362efull, 0x5780bc3e0dd45cd8ull, 0x58c0557847e07b2bull,
  0x5a0e23c34fface8bull, 0x5a1091a3fce77737ull, 0x5a48f5f496572cf7ull, 0x5b3d2eaffef56a29ull, 0x5baf886d36e682c4ull, 0x5d9525fbcb481ed1ull,
  0x5e94719ba01ad7b5ull, 0x5f9758adbcb3c1d6ull, 0x5f9df26e22962c7full, 0x5fa443a97744e2cfull, 0x605af4a0fb1b568cull, 0x607b6c1c4143d49dull,
  0x60823d3727f5b870ull, 0x62a376bd933a4a34ull, 0x62efcce3fe7a6d2full, 0x632e585c55ee0739ull, 0x633560a9fc13220eull, 0x65cd966b143deab0ull,
  0x6651828834d0a00aull, 0x66777bb75fc31284ull, 0x668d598936dc3c51ull, 0x6812a1e44c3f8926ull, 0x692e8242944c79aaull, 0x6b091dd3632fcd50ull,
  0x6be95b999093bd97ull, 0x6cc1d84748395729ull, 0x6d5f97e7ba23e6bfull, 0x6d628597f6bcc361ull, 0x6d9d0587d70a92edull, 0x6dac15f97ef71ef1ull,
  0x6dc5f122fb71d0a9ull, 0x70305b4b912446ccull, 0x706f392101cb02aeull, 0x7077644ec10d60dbull, 0x723a7dff485e4528ull, 0x732917f15ed691edull,
  0x737a1af9dc0c3fd6ull, 0x74764a4c3fddee06ull, 0x74cae0648c40cdd8ull, 0x74db79a560507bc2ull, 0x760d54e01171e71dull, 0x772e92482bf9ecc6ull,
  0x777521d2b282fd64ull, 0x77c7f842cbb38620ull, 0x78037291eeccfe90ull, 0x78fc6eb2a7710856ull, 0x7be5475b5b6e62b9ull, 0x7be8d509db138e23ull,
  0x7bf0cb2dc35a1507ull, 0x7c158273ed42d600ull, 0x7d4f432d34c77428ull, 0x7e0aa183543f7cf7ull, 0x7e489a04f2c78d15ull, 0x7eb0ca9e54f059e9ull,
  0x7f0b96aeb5d8f134ull, 0x7f7dc8a4cf14a5faull, 0x7fd5e15c0f45a645ull, 0x7fe13bcc83319e86ull, 0x801c46aed5f01b24ull, 0x807ce09cd49db057ull,
  0x80b4f247587facdeull, 0x80e19ccd7e9c3989ull, 0x81504068089e25eeull, 0x8253b05e88024918ull, 0x826567da672bdb47ull, 0x8422c4f92d13eb56ull,
  0x844bca76cc22ed0aull, 0x8463b29a68e47d63ull, 0x85295fecfb65d697ull, 0x8638d2801a507f85ull, 0x864958005d364b49ull, 0x86608391ae2f3224ull,
  0x87288c08ead5a3ffull, 0x87c01a772647bd26ull, 0x89a19a0de2cc42f4ull, 0x89ce0b1f63194226ull, 0x89e4d4fe7bf1a575ull, 0x8acabbfbd8429a41ull,
  0x8b44ed99ae561c2eull, 0x8c988e73a3242179ull, 0x8eb2ec69d26f6a36ull, 0x8efe7f624afe1231ull, 0x8f18b4d937f1b616ull, 0x8f843f384ec78967ull,
  0x8fd7f09874e0cce1ull, 0x9070d2d74f4ca392ull, 0x90f8feca7e7e0e7aull, 0x90f9b8f025e7b4e0ull, 0x9122255ed3ad43f3ull, 0x92bc5e7881512454ull,
  0x9437ae0f731b9137ull, 0x95a8c829066f7733ull, 0x972c9b60990a3e10ull, 0x994e3726e8e8f268ull, 0x9b4058bd674b1e1bull, 0x9c643c57e459e702ull,
  0x9c77eef3e5f5f440ull, 0x9d9cb7e5824ead02ull, 0x9dd503ae12ac6b82ull, 0x9dd688108f12d4caull, 0x9f3a8ad704365977ull, 0x9f9889c52f8e9f3bull,
  0x9fb116c4af29e03full, 0xa2549ecbce3498c4ull, 0xa2ae1fb93308eb73ull, 0xa3cf2b01e5533618ull, 0xa41d832797a81c02ull, 0xa6d420cacb625321ull,
  0xa7979de2b416e73bull, 0xa8dd6b90e5b1fc7bull, 0xa94a99c6fd13e835ull, 0xa984b920ef19180eull, 0xaa0043742677d3e0ull, 0xab34f24c929ce150ull,
  0xab7f1d61630c57eeull, 0xac284be5c5cbe7f1ull, 0xace4b66ccb7596d9ull, 0xae4c4542609ab38bull, 0xae5a7b9c06bc02b6ull, 0xb31b95120fc6aceaull,
  0xb41f0b545099e528ull, 0xb4ed2c90e022cacaull, 0xb507df272f23a666ull, 0xb58dfe7331b05d3cull, 0xb5fb7e4b843b3fb8ull, 0xb7660d2ff6d383e2ull,
  0xb7ad8115b7eff8ccull, 0xb8833e75a630eb28ull, 0xb9143576c034be54ull, 0xb941357b094a4a7eull, 0xb96fa2d3af245049ull, 0xbc38d092a770e793ull,
  0xbd0a2f40687ba78dull, 0xbda15b5b94d76b95ull, 0xbe154c66ed17830full, 0xc03942de4dae7dd3ull, 0xc09552fcb4a19b3aull, 0xc0dbfc915257dcdfull,
  0xc28418b376498d5cull, 0xc29c5fe16c5a8238ull, 0xc3024a57d08ac640ull, 0xc32beea9260d2a52ull, 0xc39dd6e699eb7102ull, 0xc4d5a52302b5596dull,
  0xc5e0a2ba0570537aull, 0xc7846593d893eb42ull, 0xc833a5efc44d0ca2ull, 0xc8fd25cb32c7d771ull, 0xc93b846821e2dcb5ull, 0xc9526923b0a934beull,
  0xc9a5c4ef2c7e64b8ull, 0xca6cbbbacb5e6f8bull, 0xcb2b19da22629ce4ull, 0xcbd170da344a98bdull, 0xcc5034c65c41f3d4ull, 0xcc5d645a9dbadb25ull,
  0xcd6e596d9418df93ull, 0xcdd3aa13383adf3eull, 0xce080e2e8bc31be6ull, 0xce299dd05d3417e4ull, 0xcf3b55d5ee9d1f26ull, 0xcf9f4bd9df2b5601ull,
  0xd06f8ff9a860f732ull, 0xd0e8a49f51fc6e7cull, 0xd2258d4902a70c62ull, 0xd28e2c080d3fc691ull, 0xd47c90f5180ddb64ull, 0xd586a4d93f204f35ull,
  0xd5de646a82a331b6ull, 0xd5fb934733ab7fa0ull, 0xd6949c47c2d8984full, 0xd6c73f812b0629feull, 0xd6cb29da573520c7ull, 0xd6ef730fb84dca54ull,
  0xd84dd922d6f77e64ull, 0xd8bf6a966781ce80ull, 0xda37376fc53661e1ull, 0xda459879fa1100d0ull, 0xdafa78ddb9c0fee9ull, 0xdbcd22b974da8845ull,
  0xdbcda3c237a2f2a8ull, 0xdc1799c64e2ed99full, 0xdc29e4e55ed1b4eaull, 0xdc5481e256621472ull, 0xdc79f9f9a11819f1ull, 0xdeac9e4b7f498e7cull,
  0xdeddc23a2b6623c5ull, 0xdf7e5436da617ec8ull, 0xe10bec9ead660302ull, 0xe136a5bafdca9a98ull, 0xe34649e5e60e2012ull, 0xe45cf4355fe80890ull,
  0xe47ccd20bac86606ull, 0xe49792fdac6d5206ull, 0xe4d83691c7e20e66ull, 0xe54d45e5254aa086ull, 0xe5d3580dbb8c2c7aull, 0xe8309db88650fa6cull,
  0xe96260706d9569fbull, 0xebefe9bc60c45889ull, 0xee6b1b70416e539bull, 0xee9eca36a0b107a2ull, 0xef2135395bac82caull, 0xf0a6f115449da68full,
  0xf14feeb0fb4282f4ull, 0xf17607272a8ffbaaull, 0xf1d21a2963282ecbull, 0xf34f9544eaee78acull, 0xf4cfc4429ac0fe7dull, 0xf51b4285129c5279ull,
  0xf72e38e3d63d52f5ull, 0xf75dd4f0a0cb6833ull, 0xf823e1de7bfe0d7full, 0xf83a2c85b19af89dull, 0xf8c3977cface7ec1ull, 0xf8e3e82bf4eb30ffull,
  0xf9af377c17d62a24ull, 0xf9f602e002d3e510ull, 0xfa76f6b28be8dc6full, 0xfaf088a60de5374dull, 0xfafed9d320df7772ull, 0xfb21469952d92ddaull,
  0xfbaaa546233fbd52ull, 0xfca0adfd3defea39ull, 0xfe6fee31bdd0d145ull, 0xffcd66a2c503d80bull,
};
// The same for compute shaders (SHADER_OPT_ONE_LANE).
static const uint64_t kXnOneLaneCompute[] = {
  0x07bfa21c94c5b161ull, 0x0a7f019b4a473adfull, 0x1c860759cd539930ull, 0x2f6b569e2d5bc92eull, 0x55630d60c4bf0b18ull, 0x55d87af28220c51full,
  0x5eac1f55a97b2241ull, 0x60db5a0077155d5bull, 0x62ee0ae926992910ull, 0x84f0b0b776377e40ull, 0xa463c1d99811b69dull, 0xa7b0410ca320676aull,
  0xaadfa55da9f766d4ull, 0xad70002c3da62863ull, 0xb9759034cf60373full, 0xd683fc294f916d12ull, 0xe1ae7029d75360caull, 0xe1d81158cc4b1b7aull,
  0xebe3617f6d01a6b2ull, 0xf9b4eaf6aa80a6b7ull,
};
// Of these, the ones that may also multiply without the console's rule that 0 times infinity is 0 (SHADER_OPT_PLAIN_MUL): nothing in them gets near infinity.
static const uint64_t kXnPlainMul[] = {
  0x07bfa21c94c5b161ull, 0x0a7f019b4a473adfull, 0x1c860759cd539930ull, 0x2f6b569e2d5bc92eull, 0x55630d60c4bf0b18ull, 0x55d87af28220c51full,
  0x5eac1f55a97b2241ull, 0x60db5a0077155d5bull, 0x62ee0ae926992910ull, 0x84f0b0b776377e40ull, 0xa463c1d99811b69dull, 0xa7b0410ca320676aull,
  0xaadfa55da9f766d4ull, 0xad70002c3da62863ull, 0xb9759034cf60373full, 0xd683fc294f916d12ull, 0xe1ae7029d75360caull, 0xebe3617f6d01a6b2ull,
  0xf9b4eaf6aa80a6b7ull,
};
static inline int xnOneLaneProven(void) { const char *v = getenv("XNATIVE_ONE_LANE"); return v && atoi(v) == 2; }
static inline int xnOneLaneOn(void) { const char *v = getenv("XNATIVE_ONE_LANE"); return v && atoi(v) > 0; }
static inline int xnOneLaneIn(const uint64_t *list, unsigned n, uint64_t guest) {   // in order: a search by halves
  unsigned a = 0, b = n;
  while (a < b) { const unsigned m = (a + b) / 2u; if (list[m] < guest) a = m + 1u; else b = m; }
  return a < n && list[a] == guest && xnOneLaneOn();
}
static inline int xnOneLane(uint64_t guest) { return xnOneLaneIn(kXnOneLane, sizeof kXnOneLane / sizeof *kXnOneLane, guest); }
static inline int xnOneLaneCompute(uint64_t guest) { return xnOneLaneIn(kXnOneLaneCompute, sizeof kXnOneLaneCompute / sizeof *kXnOneLaneCompute, guest); }
static inline int xnPlainMul(uint64_t guest) { return xnOneLaneIn(kXnPlainMul, sizeof kXnPlainMul / sizeof *kXnPlainMul, guest); }
// Keep the usual form even with XNATIVE_PROVEN because the first shader changes output and the rest can run slower.
static const uint64_t kXnProvenOpen[] = {0xf77c4286ull, 0x8b090156ull, 0x7e33670dull, 0x17a0082bull, 0xd5f76cebull, 0xf2656fd7ull, 0x94483b3cull, 0x1a1bbc30ull};   // the first 8 digits
static inline int xnProvenOpen(uint64_t guest) { for (unsigned i = 0; i < sizeof kXnProvenOpen / sizeof *kXnProvenOpen; i++) if (kXnProvenOpen[i] == guest >> 32) return 1; return 0; }
