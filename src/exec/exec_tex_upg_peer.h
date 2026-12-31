// exec_tex_upg_peer.h: how far flush_pending_tex_upgrades waits for the other queues, per texture (XNATIVE_TEX_UPGRADE_PEER_TRACK,
// default 1). Pure C, shared by exec_metal.m and unit tests.
// When queue `cur_hw` flushes a batch of PendingTexUpgrade items, for each peer queue `k != cur_hw`:
// - Switch off (0): wait on `peer_signaled[k]`.
// - UPGRADE_DEMAT or peer_sync_all (sparse->dense promotion, dead/unknown object): wait on `peer_signaled[k]`.
// - UPGRADE_REMAT (materialize_lazy: oldTex == NULL, previously dummy): wait only on `min(last_hw_ev[k], peer_signaled[k])`.
// - UPGRADE_PFV_COPY (copyFromTexture oldTex -> newTex): if `was_shared_lin` (peer k could write the linear backing as a raw buffer) or
//   `old_writable_uav && row_published` (a bindless UAV on peer k could have written oldTex), wait on `peer_signaled[k]`; otherwise only
//   on `min(last_hw_ev[k], peer_signaled[k])`.
// Never requests a wait past `peer_signaled[k]`.
#ifndef XNATIVE_EXEC_TEX_UPG_PEER_H
#define XNATIVE_EXEC_TEX_UPG_PEER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef XN_UPG_PEER_NEG
#define XN_UPG_PEER_NEG 0u
#endif

enum {
  XN_UPG_PEER_NEG_UAV = 1u << 0,      // ignore old_writable_uav && row_published (misses bindless UAV write on peer)
  XN_UPG_PEER_NEG_SL = 1u << 1,       // ignore was_shared_lin (misses raw-buffer write to SharedLinear on peer)
  XN_UPG_PEER_NEG_DEMAT = 1u << 2,    // skip peer wait on DEMAT / peer_sync_all
  XN_UPG_PEER_NEG_TOUCH = 1u << 3,    // ignore explicit last_hw_ev[k] touch on peer
  XN_UPG_PEER_NEG_TOGGLE = 1u << 4,   // ignore enabled == 0
};

enum {
  XN_UPG_KIND_PFV_COPY = 0u,
  XN_UPG_KIND_DEMAT = 1u,
  XN_UPG_KIND_REMAT = 2u,
};

typedef struct {
  uint8_t kind;              // XN_UPG_KIND_*
  uint8_t peer_sync_all;     // 1: force all-peer wait (sparse promotion, dead handle, demat)
  uint8_t old_writable_uav;  // 1: pre-upgrade usage had ShaderWrite or ShaderAtomic
  uint8_t row_published;     // 1: bo->row_pub_arrival != 0 (live/prior VIEWS[] row)
  uint8_t was_shared_lin;    // 1: pre-upgrade storage was SharedLinear (aliases guest buffer memory)
  uint64_t last_hw_ev[4];    // per-HW-queue explicit touch watermark (ticket number)
} XnTexUpgPeerItem;

static inline uint64_t xn_tex_upg_peer_need_one(const XnTexUpgPeerItem *u, uint32_t k, uint64_t peer_sig, int enabled) {
  if (!peer_sig) return 0ull;
  if (!enabled && !(XN_UPG_PEER_NEG & XN_UPG_PEER_NEG_TOGGLE)) return peer_sig;
  if ((u->kind == XN_UPG_KIND_DEMAT || u->peer_sync_all) && !(XN_UPG_PEER_NEG & XN_UPG_PEER_NEG_DEMAT))
    return peer_sig;
  if (u->kind == XN_UPG_KIND_PFV_COPY) {
    if (u->was_shared_lin && !(XN_UPG_PEER_NEG & XN_UPG_PEER_NEG_SL)) return peer_sig;
    if (u->old_writable_uav && u->row_published && !(XN_UPG_PEER_NEG & XN_UPG_PEER_NEG_UAV)) return peer_sig;
  }
  if (XN_UPG_PEER_NEG & XN_UPG_PEER_NEG_TOUCH) return 0ull;
  const uint64_t ev = (k < 4u) ? u->last_hw_ev[k] : peer_sig;
  return ev > peer_sig ? peer_sig : ev;
}

static inline void xn_tex_upg_peer_need_batch(const XnTexUpgPeerItem *items, uint32_t n, uint32_t cur_hw, uint32_t n_hw,
                                              const uint64_t *peer_sig, int enabled, uint64_t *out_need) {
  for (uint32_t k = 0; k < n_hw; k++) out_need[k] = 0ull;
  for (uint32_t i = 0; i < n; i++) {
    for (uint32_t k = 0; k < n_hw; k++) {
      if (k == cur_hw) continue;
      const uint64_t need = xn_tex_upg_peer_need_one(&items[i], k, peer_sig[k], enabled);
      if (need > out_need[k]) out_need[k] = need;
    }
  }
}

#ifdef __cplusplus
}
#endif

#endif
