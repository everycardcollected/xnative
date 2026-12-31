// Which other queue a texture's upgrade waits for in flush_pending_tex_upgrades (src/exec/exec_tex_upg_peer.h). CPU only; --neg: 5 planted faults
// must be caught.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t g_neg, g_fail, g_checks;
#define XN_UPG_PEER_NEG g_neg
#include "exec_tex_upg_peer.h"

#define CHECK(c, ...) do { g_checks++; if (!(c)) { if (!g_neg && g_fail < 8u) { \
  printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } g_fail++; } } while (0)

static void run_all(void) {
  const uint64_t peer[3] = {100u, 250u, 40u};
  uint64_t out[3];

  // 1. Lazy remat (materialize_lazy: oldTex == NULL) never touched on hw1/hw2 -> zero peer wait on hw0.
  XnTexUpgPeerItem remat = {.kind = XN_UPG_KIND_REMAT, .last_hw_ev = {99u, 0u, 0u, 0u}};
  xn_tex_upg_peer_need_batch(&remat, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[0] == 0u && out[1] == 0u && out[2] == 0u, "lazy remat untouched on peers -> 0 wait");

  // 2. Same lazy remat with toggle OFF (XNATIVE_TEX_UPGRADE_PEER_TRACK=0) -> baseline waits on all peers.
  xn_tex_upg_peer_need_batch(&remat, 1u, 0u, 3u, peer, 0, out);
  CHECK(out[0] == 0u && out[1] == 250u && out[2] == 40u, "toggle OFF restores baseline all-peer wait");

  // 3. PFV copy of RT-only texture touched only on hw0 -> 0 peer wait even if row_published.
  XnTexUpgPeerItem pfv_ro = {.kind = XN_UPG_KIND_PFV_COPY, .old_writable_uav = 0u, .row_published = 1u,
                             .last_hw_ev = {98u, 0u, 0u, 0u}};
  xn_tex_upg_peer_need_batch(&pfv_ro, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 0u && out[2] == 0u, "PFV copy of non-UAV texture only on hw0 -> 0 peer wait");

  // 4. PFV copy of texture explicitly touched on hw1 at ticket 210 -> waits only up to 210 (not 250!), 0 on hw2.
  XnTexUpgPeerItem pfv_t1 = pfv_ro;
  pfv_t1.last_hw_ev[1] = 210u;
  xn_tex_upg_peer_need_batch(&pfv_t1, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 210u && out[2] == 0u, "explicit hw1 touch at 210 -> exact wait 210");

  // 5. Explicit touch past peer_sig (aborted ticket) clamps cleanly to peer_sig.
  XnTexUpgPeerItem pfv_hi = pfv_ro;
  pfv_hi.last_hw_ev[1] = 999u;
  xn_tex_upg_peer_need_batch(&pfv_hi, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 250u && out[2] == 0u, "aborted ticket watermark clamps to peer_sig");

  // 6. PFV copy of UAV-writable + row-published texture -> fail-closed all-peer wait (bindless UAV on hw1 possible).
  XnTexUpgPeerItem pfv_uav = {.kind = XN_UPG_KIND_PFV_COPY, .old_writable_uav = 1u, .row_published = 1u,
                              .last_hw_ev = {98u, 0u, 0u, 0u}};
  xn_tex_upg_peer_need_batch(&pfv_uav, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 250u && out[2] == 40u, "UAV-writable + row_published -> fail-closed all-peer wait");

  // 7. PFV copy of UAV-writable texture never published to VIEWS[] -> exact explicit touch only.
  XnTexUpgPeerItem pfv_uav_unpub = pfv_uav;
  pfv_uav_unpub.row_published = 0u;
  xn_tex_upg_peer_need_batch(&pfv_uav_unpub, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 0u && out[2] == 0u, "UAV-writable but never row-published -> exact touch");

  // 8. PFV copy of SharedLinear texture -> fail-closed all-peer wait (raw buffer alias on peer).
  XnTexUpgPeerItem pfv_sl = {.kind = XN_UPG_KIND_PFV_COPY, .was_shared_lin = 1u, .last_hw_ev = {98u, 0u, 0u, 0u}};
  xn_tex_upg_peer_need_batch(&pfv_sl, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 250u && out[2] == 40u, "SharedLinear -> fail-closed all-peer wait");

  // 9. DEMAT or peer_sync_all (sparse promotion / dead handle) -> fail-closed all-peer wait.
  XnTexUpgPeerItem demat = {.kind = XN_UPG_KIND_DEMAT, .peer_sync_all = 1u};
  xn_tex_upg_peer_need_batch(&demat, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 250u && out[2] == 40u, "DEMAT -> fail-closed all-peer wait");

  XnTexUpgPeerItem sp_prom = {.kind = XN_UPG_KIND_REMAT, .peer_sync_all = 1u};
  xn_tex_upg_peer_need_batch(&sp_prom, 1u, 0u, 3u, peer, 1, out);
  CHECK(out[1] == 250u && out[2] == 40u, "sparse promotion -> fail-closed all-peer wait");

  // 10. Batch takes max across all items.
  XnTexUpgPeerItem batch[2] = {remat, pfv_t1};
  xn_tex_upg_peer_need_batch(batch, 2u, 0u, 3u, peer, 1, out);
  CHECK(out[0] == 0u && out[1] == 210u && out[2] == 0u, "batch takes per-queue max");
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {XN_UPG_PEER_NEG_UAV, "UAV_ROW_PUB"},
      {XN_UPG_PEER_NEG_SL, "SHARED_LIN"},
      {XN_UPG_PEER_NEG_DEMAT, "DEMAT_ALL"},
      {XN_UPG_PEER_NEG_TOUCH, "EXPLICIT_TOUCH"},
      {XN_UPG_PEER_NEG_TOGGLE, "TOGGLE_OFF"},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_fail = g_checks = 0;
      run_all();
      printf("neg %-15s failed_checks=%u/%u -> %s\n", negs[k].name, g_fail, g_checks, g_fail ? "caught" : "MISSED");
      caught += g_fail != 0;
    }
    if (caught == total) { printf("test_tex_upg_peer --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_tex_upg_peer --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  run_all();
  if (g_fail) { printf("test_tex_upg_peer: FAIL %u/%u checks\n", g_fail, g_checks); return 1; }
  printf("test_tex_upg_peer: OK %u checks\n", g_checks);
  return 0;
}
