// xnative_d3d12_bridge.inc: Full console D3D12.x Guest COM Proxy Bridge
// connecting translated x86-64 title calls directly to gfx (d3d12_xs + FSSM + Metal 4 exec + mem + tex).
// Included by src/app/xnative_run.m.

#include "xn_alloc_info.h"
#include "xn_slot_manifest.h"

typedef struct {
  uint64_t guest_va;
  size_t   bytes;
  _Atomic uint32_t refs;
} XnGuestBlob;

typedef struct {
  _Atomic uint32_t refs;
  uint32_t kind;
  uint64_t param0;
} XnDummyD3dObj;

// Slots that use console C-style sret (RCX = &ret_out, RDX = This) instead of RCX = This.
static int com_is_sret_slot(uint32_t kind, uint32_t slot) {
  if (kind == COM_KIND_D3D_DEV && (slot == 25 || slot == 26 || slot == 43 || slot == 108)) return 1;
  if (kind == COM_KIND_D3D_QUEUE && slot == 20) return 1;
  if (kind == COM_KIND_D3D_RES && slot == 10) return 1;
  if (kind == COM_KIND_D3D_HEAP && slot == 8) return 1;
  if (kind == COM_KIND_D3D_MEMHEAP && slot == 8) return 1;
  return 0;
}

static uint64_t d3d_read_stack_u64(XnRuntime *rt, uint64_t rsp, uint32_t arg_index) {
  // arg_index >= 4: [RSP + 0x28 + (arg_index - 4)*8]
  uint64_t v = 0;
  hostRead(m30GlueHostRt(rt->glue), rsp + 0x28ull + (uint64_t)(arg_index - 4) * 8ull, &v, 8);
  return v;
}

static float d3d_arg_f32(cpu_ctx *ctx, unsigned xmm_idx) {
  cpu_ymm y;
  cpu_ctx_get_ymm(ctx, xmm_idx, &y);
  float f = 0.0f;
  memcpy(&f, &y.u32[0], 4);
  return f;
}

static void d3d_set_event_cb(void *ctx, HANDLE ev) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (ev) osSetEvent(m30GlueWin32(rt->glue), (OS_HANDLE)(uintptr_t)ev);
}

static void on_xs_trap_log(void *ctx, const GfxXsTrapInfo *info) {
  (void)ctx;
  rt_log("GFX_XS TRAP: %s slot=%u (+0x%x)", info->iface ? info->iface : "?", info->slot, info->byte_offset);
}

static void d3d_log_cb(void *ctx, const char *line) {
  (void)ctx;
  if (line && strstr(line, "amplification shader")) return;
  static _Atomic uint32_t dlog_n = 0;
  if (atomic_fetch_add(&dlog_n, 1) < 60) rt_log("gfx: %s", line ? line : "");
}

static int d3d_reflect_cb(void *ctx, const void *guest, size_t bytes,
                          const ShaderReflect *refl, GfxBindMap *map) {
  XnRuntime *rt = (XnRuntime *)ctx;
  int rc = gfxFssmReflectAdapter(&rt->fssm_ctx, guest, bytes, refl, map);
  if (rc == 0) {
    rt_log("FSSM reflect rc=0 err=%s why=%s (bytes=%zu refl_uw=%u)",
           fssm_err_name(rt->fssm_ctx.last_err), rt->fssm_ctx.last_why, bytes,
           refl ? refl->user_words : 0u);
  }
  return rc;
}

typedef struct {
  XnRuntime *rt;
  HostRt *hrt;
  void *inner_queue;
} XnPageMapBridgeCtx;

static int cpm_read_guest(void *vctx, uint64_t va, void *dst, size_t len) {
  XnPageMapBridgeCtx *c = (XnPageMapBridgeCtx *)vctx;
  return hostRead(c->hrt, va, dst, len);
}
static uint32_t cpm_page_at(void *vctx, uint64_t pool_va) {
  XnPageMapBridgeCtx *c = (XnPageMapBridgeCtx *)vctx;
  return memPageAt(c->rt->mem, pool_va);
}
static int cpm_submit_scatter(void *vctx, const uint64_t *vas, const uint32_t *pgs, uint32_t n) {
  XnPageMapBridgeCtx *c = (XnPageMapBridgeCtx *)vctx;
  return rt_gpu_map_queue_scatter(c->rt, c->inner_queue, vas, pgs, n);
}
static void cpm_log_msg(void *vctx, const char *msg) {
  (void)vctx;
  rt_log("%s", msg ? msg : "");
}

static void d3d_note_pix_marker(XnRuntime *rt, HostRt *hrt, int is_queue, uint32_t slot, uint64_t *g) {
  uint32_t meta = 0u, sz = 0u;
  uint8_t buf[128];
  const void *data_ptr = NULL;
  uint32_t read_sz = 0u;
  int has_payload = is_queue ? (slot == 11u || slot == 12u) : (slot == 56u || slot == 57u);
  if (has_payload) {
    meta = (uint32_t)g[CPU_RDX];
    uint64_t data_va = g[CPU_R8];
    sz = (uint32_t)g[CPU_R9];
    if ((meta == GFX_PIX_META_UNICODE || meta == GFX_PIX_META_ANSI) && data_va != 0ull && sz > 0u) {
      read_sz = sz > sizeof buf ? (uint32_t)sizeof buf : sz;
      if (hostRead(hrt, data_va, buf, read_sz) == 0) {
        data_ptr = buf;
      } else {
        read_sz = 0u;
      }
    }
  }
  gfxPixRecordCall(&rt->pix_counters, is_queue, slot, meta, data_ptr, read_sz, NULL, 0u);
}

// Forward declarations for recursive proxy wrapping
static void com_dispatch_d3d_dev(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr);
static void com_dispatch_d3d_queue(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr);
static void com_dispatch_d3d_list(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr);
static void com_dispatch_d3d_child(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr);
static void com_dispatch_dxgi(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr);
static void d3d_log_unimpl(XnRuntime *rt, cpu_ctx *ctx, const char *iface, uint32_t slot);

static int is_dxgi_device_iid(const char *gstr) {
  return strcmp(gstr, "54ec77fa-1377-44e6-8c32-88fd5f44c84c") == 0 || // IDXGIDevice
         strcmp(gstr, "77db970f-6276-48ba-ba28-070143b4392c") == 0 || // IDXGIDevice1
         strcmp(gstr, "05008617-fbfd-4051-a790-144884b4f6a9") == 0 || // IDXGIDevice2
         strcmp(gstr, "6007896c-3244-4afd-bf18-a6d3beda5023") == 0 || // IDXGIDevice3
         strcmp(gstr, "95b4f95f-d8da-4ca4-9ee6-3b76d5968a10") == 0 || // IDXGIDevice4
         strcmp(gstr, "aec22fb8-76f3-4639-9be0-28eb43a67a2e") == 0;   // IDXGIObject
}

static uint64_t dxgi_alloc_obj(XnRuntime *rt, uint32_t kind) {
  XnDummyD3dObj *obj = calloc(1, sizeof *obj);
  if (!obj) return 0;
  atomic_store(&obj->refs, 1);
  obj->kind = kind;
  return com_alloc_proxy(rt, kind, obj, NULL);
}

static void com_dispatch_dxgi(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);
  XnDummyD3dObj *o = (XnDummyD3dObj *)host_ptr;
  if (!o) { g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return; }

  if (slot == 0) { // QueryInterface(this, riid, **ppv)
    if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
    char gstr[40] = {0};
    if (g[CPU_RDX]) { uint8_t gb[16] = {0}; hostRead(hrt, g[CPU_RDX], gb, 16); fmt_guid_le(gb, gstr); }
    atomic_fetch_add(&o->refs, 1);
    hostWrite(hrt, g[CPU_R8], &obj_va, 8);
    g[CPU_RAX] = 0; return;
  }
  if (slot == 1) { g[CPU_RAX] = atomic_fetch_add(&o->refs, 1) + 1; return; }
  if (slot == 2) {
    uint32_t prev = atomic_fetch_sub(&o->refs, 1);
    if (prev <= 1) { com_release_proxy(rt, obj_va); free(o); g[CPU_RAX] = 0; }
    else g[CPU_RAX] = prev - 1;
    return;
  }
  if (slot == 3 || slot == 4 || slot == 5) { g[CPU_RAX] = (slot == 5) ? (uint64_t)(uint32_t)E_FAIL : 0; return; }
  if (slot == 6) { // IDXGIObject::GetParent(this, riid, **ppParent)
    uint64_t out_va = (kind == COM_KIND_DXGI_ADAPTER) ? dxgi_alloc_obj(rt, COM_KIND_DXGI_FACTORY)
                    : (kind == COM_KIND_DXGI_OUTPUT)  ? dxgi_alloc_obj(rt, COM_KIND_DXGI_ADAPTER)
                                                      : dxgi_alloc_obj(rt, COM_KIND_DXGI_FACTORY);
    if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &out_va, 8);
    g[CPU_RAX] = 0; return;
  }

  if (kind == COM_KIND_DXGI_DEV) {
    if (slot == 7) { // IDXGIDevice::GetAdapter(this, **ppAdapter)
      uint64_t ad_va = dxgi_alloc_obj(rt, COM_KIND_DXGI_ADAPTER);
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &ad_va, 8);
      rt_log("DXGI IDXGIDevice::GetAdapter -> S_OK proxy=0x%llx", (unsigned long long)ad_va);
      g[CPU_RAX] = 0; return;
    }
    g[CPU_RAX] = 0; return;
  }

  if (kind == COM_KIND_DXGI_ADAPTER) {
    if (slot == 7) { // IDXGIAdapter::EnumOutputs(this, Output, **ppOutput)
      uint32_t idx = (uint32_t)g[CPU_RDX];
      if (idx > 0) {
        uint64_t zero = 0;
        if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &zero, 8);
        g[CPU_RAX] = 0x887A0002u; // DXGI_ERROR_NOT_FOUND
        return;
      }
      uint64_t out_va = dxgi_alloc_obj(rt, COM_KIND_DXGI_OUTPUT);
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], &out_va, 8);
      rt_log("DXGI IDXGIAdapter::EnumOutputs(0) -> S_OK proxy=0x%llx", (unsigned long long)out_va);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 8 || slot == 10 || slot == 11) { // GetDesc / GetDesc1 / GetDesc2
      struct {
        uint16_t desc[128];
        uint32_t vendor_id, device_id, subsys_id, revision;
        uint64_t ded_vram, ded_sys, shared_sys;
        uint32_t luid_lo; int32_t luid_hi;
        uint32_t flags, graphics_preempt, compute_preempt;
      } ad;
      memset(&ad, 0, sizeof ad);
      const char *name = (rt_console_mode_explicit() && g_console_mode == 0x60u) ? "Xbox Series S GPU (Metal 4)" : "Xbox Series X GPU (Metal 4)";
      for (size_t i = 0; name[i] && i < 127; i++) ad.desc[i] = (uint16_t)name[i];
      ad.vendor_id = 0x1002; ad.device_id = 0x13fe;
      ad.ded_vram = 10ull << 30; ad.shared_sys = 6ull << 30;
      ad.luid_lo = 1;
      size_t sz = (slot == 8) ? 296 : (slot == 10 ? 304 : sizeof ad);
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &ad, sz);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 14) { // QueryVideoMemoryInfo(this, nodeIdx, segGroup, *info)
      uint64_t info[4] = { 12ull << 30, 0, 12ull << 30, 0 };
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], info, sizeof info);
      g[CPU_RAX] = 0; return;
    }
    d3d_log_unimpl(rt, ctx, "IDXGIAdapter", slot);
    g[CPU_RAX] = 0; return;
  }

  if (kind == COM_KIND_DXGI_OUTPUT) {
    if (slot == 7) { // IDXGIOutput::GetDesc(this, *pDesc) — 96 bytes
      struct {
        uint16_t device_name[32];
        int32_t left, top, right, bottom;
        uint32_t attached, rotation;
        uint64_t hmonitor;
      } od;
      memset(&od, 0, sizeof od);
      const char *dn = "\\\\.\\DISPLAY1";
      for (size_t i = 0; dn[i] && i < 31; i++) od.device_name[i] = (uint16_t)dn[i];
      uint32_t out_w = 3840u, out_h = 2160u;
      xnScaleDisplayDims(&rt->scale, &out_w, &out_h);
      od.right = (int32_t)out_w; od.bottom = (int32_t)out_h;
      od.attached = 1; od.rotation = 1; od.hmonitor = 0x4d4f4e31ull;
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &od, sizeof od);
      rt_log("DXGI IDXGIOutput::GetDesc -> %ux%u", out_w, out_h);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 8) { // GetDisplayModeList(this, fmt, flags, *pNumModes, *pDesc)
      typedef struct { uint32_t w, h, rn, rd, fmt, scan, scale; } ModeDesc;
      uint32_t fmt = (uint32_t)g[CPU_RDX];
      uint32_t mw[8] = {0}, mh[8] = {0};
      uint32_t nmodes = xnScaleDisplayModes(&rt->scale, mw, mh, 8u);
      ModeDesc modes[8];
      for (uint32_t i = 0; i < nmodes; i++) {
        modes[i] = (ModeDesc){mw[i], mh[i], 60, 1, fmt, 1, 0};
      }
      uint32_t req = 0;
      if (g[CPU_R9]) hostRead(hrt, g[CPU_R9], &req, 4);
      uint64_t arr_va = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      if (!arr_va) {
        if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &nmodes, 4);
      } else {
        uint32_t n = req < nmodes ? req : nmodes;
        hostWrite(hrt, arr_va, modes, n * sizeof(ModeDesc));
        if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &n, 4);
      }
      g[CPU_RAX] = 0; return;
    }
    if (slot == 9) { // FindClosestMatchingMode(this, *toMatch, *closest, *dev)
      uint8_t m[28] = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], m, sizeof m);
      if (rt->scale.display_res_set) {
        uint32_t req_w = 0, req_h = 0;
        memcpy(&req_w, m + 0, 4); memcpy(&req_h, m + 4, 4);
        uint32_t mw[8] = {0}, mh[8] = {0};
        uint32_t nmodes = xnScaleDisplayModes(&rt->scale, mw, mh, 8u);
        if (nmodes > 0) {
          uint32_t best_w = mw[0], best_h = mh[0];
          if (req_w == 0 && req_h == 0) {
            best_w = mw[nmodes - 1]; best_h = mh[nmodes - 1];
          } else {
            uint32_t rw_lim = req_w ? req_w : UINT32_MAX;
            uint32_t rh_lim = req_h ? req_h : UINT32_MAX;
            for (uint32_t i = 0; i < nmodes; i++) {
              if (mw[i] <= rw_lim && mh[i] <= rh_lim) {
                best_w = mw[i]; best_h = mh[i];
              }
            }
          }
          memcpy(m + 0, &best_w, 4); memcpy(m + 4, &best_h, 4);
        }
      }
      if (g[CPU_R8]) hostWrite(hrt, g[CPU_R8], m, sizeof m);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 10) { g[CPU_RAX] = 0; return; } // WaitForVBlank
    if (slot == 19) { // IDXGIOutput6::GetDesc1(this, *pDesc1)
      uint8_t buf[160] = {0};
      const char *dn = "\\\\.\\DISPLAY1";
      uint16_t *w = (uint16_t *)buf;
      for (size_t i = 0; dn[i] && i < 31; i++) w[i] = (uint16_t)dn[i];
      uint32_t out_w = 3840u, out_h = 2160u;
      xnScaleDisplayDims(&rt->scale, &out_w, &out_h);
      int32_t rc[4] = {0, 0, (int32_t)out_w, (int32_t)out_h};
      memcpy(buf + 64, rc, 16);
      uint32_t att = 1, rot = 1, bpc = 8;
      memcpy(buf + 80, &att, 4); memcpy(buf + 84, &rot, 4);
      uint64_t hmon = 0x4d4f4e31ull;
      memcpy(buf + 88, &hmon, 8);
      memcpy(buf + 96, &bpc, 4);
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], buf, sizeof buf);
      g[CPU_RAX] = 0; return;
    }
    if (slot == 21) { // console IDXGIOutput display/HDR/VRR capability query
      uint32_t zero = 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &zero, 4);
      g[CPU_RAX] = 0; return;
    }
    d3d_log_unimpl(rt, ctx, "IDXGIOutput", slot);
    g[CPU_RAX] = 0; return;
  }

  d3d_log_unimpl(rt, ctx, "IDXGIFactory", slot);
  g[CPU_RAX] = 0;
}

// No place left: the new list is released and *hr says so, never success with a null list.
static uint64_t d3d_wrap_list(XnRuntime *rt, GfxXsCommandList *list, HRESULT *hr) {
  // Inline kill-switches: [list+0x18]=0, [list+0x28]=0, [list+0x30]=0 disable inline PM4 / DispatchX!
  uint64_t iw[6] = {0, 0, 0, 0, 0, 0};
  uint64_t va = com_alloc_proxy(rt, COM_KIND_D3D_LIST, list, iw);
  if (!va) {
    list->v->Release(list);
    *hr = E_OUTOFMEMORY;
  }
  return va;
}

// Helper: copy shader bytecode blob from guest VA into a temporary host buffer (brackets safely via hostRead).
static void *d3d_copy_guest_blob(XnRuntime *rt, uint64_t va, size_t len) {
  if (!va || !len || len > (64u << 20)) return NULL;
  void *buf = malloc(len);
  if (!buf) return NULL;
  if (hostRead(m30GlueHostRt(rt->glue), va, buf, len) != 0) {
    free(buf);
    return NULL;
  }
  return buf;
}

static void d3d_log_unimpl(XnRuntime *rt, cpu_ctx *ctx, const char *iface, uint32_t slot) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  uint64_t caller = 0;
  hostRead(m30GlueHostRt(rt->glue), g[CPU_RSP], &caller, 8);
  OsModule *m = osModuleAt(&rt->space, caller);
  rt_log("D3D12 UNIMPL %s slot=%u (+0x%x) caller=0x%llx (%s+0x%llx) rdx=0x%llx r8=0x%llx r9=0x%llx -> E_NOTIMPL",
         iface, slot, slot * 8u, (unsigned long long)caller,
         m ? m->name : "?", m ? (unsigned long long)(caller - m->base) : 0ull,
         (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
}

// Check the slot before dispatching each D3D12 call.
// A slot the generated manifest does not admit (refuse or unknown) returns E_NOTIMPL and logs SLOT_UNKNOWN (slot, caller
// RVA, first args); admitted slots go to their unchanged handlers with no log. Every call bumps SLOT_COUNT, and the
// first call per slot keeps SLOT_FIRST for xn_slot_dump.
static XnSlotCounters g_slot_counters;

typedef struct { XnRuntime *rt; cpu_ctx *ctx; } D3dSlotHookCtx;

static uint64_t d3d_slot_hook_caller(void *p) {
  D3dSlotHookCtx *hc = (D3dSlotHookCtx *)p;
  uint64_t caller = 0;
  hostRead(m30GlueHostRt(hc->rt->glue), cpu_ctx_gpr(hc->ctx)[CPU_RSP], &caller, 8);
  return caller;
}

static const char *d3d_slot_hook_module(void *p, uint64_t va, uint64_t *base) {
  OsModule *m = osModuleAt(&((D3dSlotHookCtx *)p)->rt->space, va);
  if (!m) return NULL;
  *base = m->base;
  return m->name;
}

// Same bytes as rt_log("%s", line), in one write(2) so concurrent SLOT_UNKNOWN lines never interleave.
static void d3d_slot_hook_log(void *p, const char *line) {
  (void)p;
  (void)xn_slot_write_line(STDERR_FILENO, "[xnative] ", line);
}

XN_SLOT_KIND_STATIC_ASSERTS  // generated kind ids == XnComKind

// pre == 0: dispatcher entry (every call counted; refused/unknown trap). pre == 1: com_slot_trampoline, before receiver
// validation (refused/unknown only; admitted slots return 0 untouched and are counted at the dispatcher).
static inline int d3d_slot_gate_call(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, int pre) {
  uint64_t *g = cpu_ctx_gpr(ctx);
  const uint64_t a[4] = {g[CPU_RCX], g[CPU_RDX], g[CPU_R8], g[CPU_R9]};
  D3dSlotHookCtx hc = {rt, ctx};
  const XnSlotHooks h = {&hc, d3d_slot_hook_caller, d3d_slot_hook_module, d3d_slot_hook_log};
  uint32_t hr = pre ? xn_slot_pretrap_kind(&g_slot_counters, kind, slot, a, &h)
                    : xn_slot_trap_kind(&g_slot_counters, kind, slot, a, &h);
  if (!hr) return 0;
  g[CPU_RAX] = (uint64_t)hr;
  return 1;
}

static inline int d3d_slot_trap(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot) {
  return d3d_slot_gate_call(rt, ctx, kind, slot, 0);
}

static int d3d_slot_pretrap(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot) {
  return d3d_slot_gate_call(rt, ctx, kind, slot, 1);
}

// ---- ID3D12Device11_XS (160 slots) ----
static void com_dispatch_d3d_dev(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  if (d3d_slot_trap(rt, ctx, kind, slot)) return;
  (void)kind;
  GfxXsDevice *dev = (GfxXsDevice *)host_ptr;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);

  // SRET slots first (RCX = &ret, RDX = This!)
  if (slot == 25 || slot == 108) { // GetResourceAllocationInfo / GetResourceAllocationInfo2
    uint64_t ret_va = g[CPU_RCX];
    uint32_t visible_mask = (uint32_t)g[CPU_R8];
    uint32_t n = (uint32_t)g[CPU_R9];
    uint64_t descs_va = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
    uint64_t each_va = (slot == 108) ? d3d_read_stack_u64(rt, g[CPU_RSP], 5) : 0;
    typedef struct { uint64_t offset, align, size; } AllocInfo1;
    D3D12_RESOURCE_DESC few[XN_ALLOC_FEW], *descs = xnAllocRoom(few, n, sizeof *few);
    AllocInfo1 few_each[XN_ALLOC_FEW], *each = each_va ? xnAllocRoom(few_each, n, sizeof *few_each) : few_each;
    int have = n && descs_va && descs && each;
    if (have && slot == 108) {
      // D3D12_RESOURCE_DESC1 is 72 bytes (56B D3D12_RESOURCE_DESC + 12B SamplerFeedbackMipRegion + 4B pad)
      for (uint32_t i = 0; i < n && have; i++)
        have = hostRead(hrt, descs_va + (uint64_t)i * 72ull, &descs[i], sizeof(D3D12_RESOURCE_DESC)) == 0;
    } else if (have) {
      have = hostRead(hrt, descs_va, descs, n * sizeof(D3D12_RESOURCE_DESC)) == 0;
    }
    D3D12_RESOURCE_ALLOCATION_INFO ai = {0};
    if (n && !have) {   // never an answer for some of them only
      ai.SizeInBytes = ~0ull;
      xnAlarmBad(XN_ALARM_CALL_SKIPPED, "GetResourceAllocationInfo, descriptions not taken", 1, "slot %u, %u at 0x%llx", slot, n, (unsigned long long)descs_va);
      rt_log("D3D12 GetResourceAllocationInfo REFUSED: slot=%u, %u descriptions at 0x%llx: too many, unreadable or no memory", slot, n,
             (unsigned long long)descs_va);
    } else if (n) {
      if (each_va) {
        uint64_t off = 0, maxa = 0;
        int failed = 0;
        for (uint32_t i = 0; i < n; i++) {
          D3D12_RESOURCE_ALLOCATION_INFO one = {0};
          dev->v->GetResourceAllocationInfo(&one, dev, visible_mask, 1, &descs[i]);
          if (one.SizeInBytes == ~0ull) {
            each[i] = (AllocInfo1){~0ull, 0, ~0ull};
            failed = 1;
            continue;
          }
          uint64_t a = one.Alignment ? one.Alignment : 1ull;
          off = (off + a - 1ull) & ~(a - 1ull);
          each[i] = (AllocInfo1){off, a, one.SizeInBytes};
          off += one.SizeInBytes;
          if (a > maxa) maxa = a;
        }
        hostWrite(hrt, each_va, each, n * sizeof(AllocInfo1));
        if (failed) { ai.SizeInBytes = ~0ull; ai.Alignment = 0; }
        else {
          if (!maxa) maxa = 65536ull;
          ai.Alignment = maxa;
          ai.SizeInBytes = (off + maxa - 1ull) & ~(maxa - 1ull);
        }
      } else {
        dev->v->GetResourceAllocationInfo(&ai, dev, visible_mask, n, descs);
      }
      if (ai.SizeInBytes == ~0ull) {
        GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
        rt_log("D3D12 GetResourceAllocationInfo FAILED (n=%u, first: dim=%u w=%llu h=%u d=%u mips=%u fmt=%u sc=%u lay=0x%x fl=0x%x): %s: %s",
               n, descs[0].Dimension, (unsigned long long)descs[0].Width, descs[0].Height, descs[0].DepthOrArraySize,
               descs[0].MipLevels, descs[0].Format, descs[0].SampleDesc.Count, descs[0].Layout, descs[0].Flags,
               ref.where, ref.why);
      }
    }
    xnAllocRoomDone(few, descs);
    xnAllocRoomDone(few_each, each);
    if (ret_va) hostWrite(hrt, ret_va, &ai, sizeof ai);
    g[CPU_RAX] = ret_va;
    return;
  }
  if (slot == 26) { // GetCustomHeapProperties(ret, This, nodeMask, heapType)
    uint64_t ret_va = g[CPU_RCX];
    D3D12_HEAP_PROPERTIES hp = {0};
    dev->v->GetCustomHeapProperties(&hp, dev, (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9]);
    if (ret_va) hostWrite(hrt, ret_va, &hp, sizeof hp);
    g[CPU_RAX] = ret_va;
    return;
  }
  if (slot == 43) { // GetAdapterLuid(ret, This)
    uint64_t ret_va = g[CPU_RCX];
    LUID luid = {0};
    dev->v->GetAdapterLuid(dev, &luid);
    if (ret_va) hostWrite(hrt, ret_va, &luid, sizeof luid);
    g[CPU_RAX] = ret_va;
    return;
  }

  switch (slot) {
    case 0: { // QueryInterface(this, riid, ppv)
      if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
      char gstr[40] = {0};
      if (g[CPU_RDX]) { uint8_t gb[16] = {0}; hostRead(hrt, g[CPU_RDX], gb, 16); fmt_guid_le(gb, gstr); }
      if (is_dxgi_device_iid(gstr)) {
        uint64_t dxgi_va = dxgi_alloc_obj(rt, COM_KIND_DXGI_DEV);
        hostWrite(hrt, g[CPU_R8], &dxgi_va, 8);
        rt_log("D3D12 Device::QueryInterface(IDXGIDevice %s) -> S_OK proxy=0x%llx", gstr, (unsigned long long)dxgi_va);
        g[CPU_RAX] = 0; return;
      }
      dev->v->AddRef(dev);
      hostWrite(hrt, g[CPU_R8], &obj_va, 8);
      g[CPU_RAX] = 0; return;
    }
    case 1: g[CPU_RAX] = dev->v->AddRef(dev); return;
    case 2: { uint32_t rc = dev->v->Release(dev); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
    case 3: g[CPU_RAX] = (uint64_t)(uint32_t)E_FAIL; return; // GetPrivateData
    case 4: case 5: case 6: g[CPU_RAX] = 0; return; // SetPrivateData*, SetName
    case 7: g[CPU_RAX] = dev->v->GetNodeCount(dev); return;

    case 8:   // CreateCommandQueue(this, *desc, riid, **ppv)
    case 48: { // CreateCommandQueueX(this, *descX, riid, **ppv)
      D3D12XBOX_COMMAND_QUEUE_DESC qd = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &qd, slot == 48 ? sizeof qd : sizeof(D3D12_COMMAND_QUEUE_DESC));
      // Gen9 console command queue desc places Flags at +0x04 (qd.Priority in compat struct);
      // standard D3D12_COMMAND_QUEUE_DESC places Flags at +0x08 (qd.Flags).
      uint32_t qflags = (slot == 48) ? (uint32_t)qd.Priority : qd.Flags;
      gfxConsoleNoteQueueFlags(&rt->console_state, qd.Type, qflags);
      GfxXsQueue *q = NULL;
      HRESULT hr = (slot == 48)
        ? dev->v->CreateCommandQueueX(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q)
        : dev->v->CreateCommandQueue(dev, (const D3D12_COMMAND_QUEUE_DESC *)&qd, &IID_ID3D12CommandQueue, (void **)&q);
      uint64_t out_va = (XN_SUCCEEDED(hr) && q) ? com_alloc_proxy(rt, COM_KIND_D3D_QUEUE, q, NULL) : 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &out_va, 8);
      rt_log("D3D12 Device::CreateCommandQueue%s(type=%u flags=0x%x) -> 0x%08x proxy=0x%llx",
             slot == 48 ? "X" : "", qd.Type, qflags, (unsigned)hr, (unsigned long long)out_va);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 49: { // SetDriverHintX(this, feature@RDX, value@R8) -> UINT64
      gfxConsoleNoteDriverHint(&rt->console_state, 1, g[CPU_RDX], g[CPU_R8]);
      g[CPU_RAX] = 0; return;
    }

    case 9: { // CreateCommandAllocator(this, type, riid, **ppv)
      GfxXsAllocator *al = NULL;
      HRESULT hr = dev->v->CreateCommandAllocator(dev, (uint32_t)g[CPU_RDX], &IID_ID3D12CommandAllocator, (void **)&al);
      uint64_t out_va = (XN_SUCCEEDED(hr) && al) ? com_alloc_proxy(rt, COM_KIND_D3D_ALLOC, al, NULL) : 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 57: { // Deserialize / CreatePipelineStateFromSerializedDataX (console precompiled PSO cache)
      // Return E_NOTIMPL cleanly so title falls back to CreateGraphics/ComputePipelineState / Stream.
      if (g[CPU_R9]) { uint64_t z = 0; hostWrite(hrt, g[CPU_R9], &z, 8); }
      g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }

    case 10:   // CreateGraphicsPipelineState(this, *desc, riid, **ppv)
    case 55:   // CreatePipelineStateX_Graphics1
    case 60: { // GraphicsX
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &desc, sizeof desc);
      if (desc.pRootSignature) {
        desc.pRootSignature = (ID3D12RootSignature *)com_unwrap_proxy(rt, (uint64_t)(uintptr_t)desc.pRootSignature, COM_KIND_D3D_RS);
      }
      void *vs_buf = d3d_copy_guest_blob(rt, (uint64_t)(uintptr_t)desc.VS.pShaderBytecode, desc.VS.BytecodeLength);
      void *ps_buf = d3d_copy_guest_blob(rt, (uint64_t)(uintptr_t)desc.PS.pShaderBytecode, desc.PS.BytecodeLength);
      if (vs_buf) desc.VS.pShaderBytecode = vs_buf; else { desc.VS.pShaderBytecode = NULL; desc.VS.BytecodeLength = 0; }
      if (ps_buf) desc.PS.pShaderBytecode = ps_buf; else { desc.PS.pShaderBytecode = NULL; desc.PS.BytecodeLength = 0; }
      const int had_hs = desc.HS.pShaderBytecode && desc.HS.BytecodeLength, had_ds = desc.DS.pShaderBytecode && desc.DS.BytecodeLength,
                had_gs = desc.GS.pShaderBytecode && desc.GS.BytecodeLength;
      if (had_hs || had_ds || had_gs)
        xnAlarmBad(XN_ALARM_CALL_SKIPPED, "tessellation or geometry shader taken out of a pipeline", 1, "hull %d domain %d geometry %d", had_hs, had_ds, had_gs);
      desc.DS.pShaderBytecode = NULL; desc.DS.BytecodeLength = 0;
      desc.HS.pShaderBytecode = NULL; desc.HS.BytecodeLength = 0;
      desc.GS.pShaderBytecode = NULL; desc.GS.BytecodeLength = 0;
      D3D12_INPUT_ELEMENT_DESC elems[32];
      char sem_names[32][64];
      if (desc.InputLayout.NumElements > 0 && desc.InputLayout.pInputElementDescs) {
        uint32_t ne = xnAlarmLimit("vertex elements", desc.InputLayout.NumElements, 32);
        hostRead(hrt, (uint64_t)(uintptr_t)desc.InputLayout.pInputElementDescs, elems, ne * sizeof(D3D12_INPUT_ELEMENT_DESC));
        for (uint32_t i = 0; i < ne; i++) {
          read_guest_cstr(rt, (uint64_t)(uintptr_t)elems[i].SemanticName, sem_names[i], sizeof sem_names[i]);
          elems[i].SemanticName = sem_names[i];
        }
        desc.InputLayout.pInputElementDescs = elems;
        desc.InputLayout.NumElements = ne;
      } else {
        desc.InputLayout.pInputElementDescs = NULL;
        desc.InputLayout.NumElements = 0;
      }
      uint64_t ppv_va = (slot == 60) ? d3d_read_stack_u64(rt, g[CPU_RSP], 5)
                      : (slot == 55) ? d3d_read_stack_u64(rt, g[CPU_RSP], 4)
                                     : g[CPU_R9];
      ID3D12PipelineState *pso = NULL;
      HRESULT hr = dev->v->CreateGraphicsPipelineState(dev, &desc, &IID_ID3D12PipelineState, (void **)&pso);
      free(vs_buf); free(ps_buf);
      uint64_t out_va = (XN_SUCCEEDED(hr) && pso) ? com_alloc_proxy(rt, COM_KIND_D3D_PSO, pso, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      if (XN_FAILED(hr)) {
        uint64_t fn = atomic_fetch_add_explicit(&rt->stat_pso_fail, 1, memory_order_relaxed);
        if (fn < 12) {
          GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
          rt_log("D3D12 Device::CreateGraphicsPSO(slot=%u) FAILED 0x%08x (%s: %s)", slot, (unsigned)hr, ref.where, ref.why);
        }
      } else {
        atomic_fetch_add_explicit(&rt->stat_pso_ok, 1, memory_order_relaxed);
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 67:   // CreatePipelineState_Stream (ID3D12Device2::CreatePipelineState)
    case 86: { // CreatePipelineStateX_MeshOrRT (PipelineStream)
      D3D12_PIPELINE_STATE_STREAM_DESC sd = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &sd, sizeof sd);
      if (!sd.SizeInBytes || sd.SizeInBytes > 65536u || !sd.pPipelineStateSubobjectStream) {
        if (g[CPU_R9]) { uint64_t z = 0; hostWrite(hrt, g[CPU_R9], &z, 8); }
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint8_t *buf = malloc(sd.SizeInBytes);
      if (!buf || hostRead(hrt, (uint64_t)(uintptr_t)sd.pPipelineStateSubobjectStream, buf, sd.SizeInBytes) != 0) {
        free(buf);
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      // Translate guest pointers inside PSO stream subobjects (RS proxy, shader blobs, input layout)
      void *temp_allocs[16] = {0};
      uint32_t ntemp = 0;
      D3D12_INPUT_ELEMENT_DESC elems[32];
      char sem_names[32][64];
      size_t at = 0, n = sd.SizeInBytes;
      GfxPsoSub sub;
      while (gfxPsoStreamNext(buf, n, at, 1, &sub) == 1) {
        size_t body = sub.body_off;
        if (sub.kind == GFX_PSO_SUB_ROOT_SIGNATURE) {
          uint64_t rs_va = 0; memcpy(&rs_va, buf + body, 8);
          void *rs_p = com_unwrap_proxy(rt, rs_va, COM_KIND_D3D_RS);
          memcpy(buf + body, &rs_p, 8);
        } else if (sub.kind == GFX_PSO_SUB_VS || sub.kind == GFX_PSO_SUB_PS || sub.kind == GFX_PSO_SUB_CS ||
                   sub.kind == GFX_PSO_SUB_MS || sub.kind == GFX_PSO_SUB_AS || sub.kind == GFX_PSO_SUB_DS ||
                   sub.kind == GFX_PSO_SUB_HS || sub.kind == GFX_PSO_SUB_GS) {
          D3D12_SHADER_BYTECODE bc = {0}; memcpy(&bc, buf + body, 16);
          void *cp = d3d_copy_guest_blob(rt, (uint64_t)(uintptr_t)bc.pShaderBytecode, bc.BytecodeLength);
          if (cp && ntemp < 16) temp_allocs[ntemp++] = cp;
          bc.pShaderBytecode = cp;
          if (!cp) bc.BytecodeLength = 0;
          memcpy(buf + body, &bc, 16);
        } else if (sub.kind == GFX_PSO_SUB_INPUT_LAYOUT) {
          D3D12_INPUT_LAYOUT_DESC il = {0}; memcpy(&il, buf + body, sizeof il);
          if (il.NumElements && il.pInputElementDescs) {
            uint32_t ne = il.NumElements > 32 ? 32 : il.NumElements;
            hostRead(hrt, (uint64_t)(uintptr_t)il.pInputElementDescs, elems, ne * sizeof(D3D12_INPUT_ELEMENT_DESC));
            for (uint32_t ei = 0; ei < ne; ei++) {
              read_guest_cstr(rt, (uint64_t)(uintptr_t)elems[ei].SemanticName, sem_names[ei], sizeof sem_names[ei]);
              elems[ei].SemanticName = sem_names[ei];
            }
            il.pInputElementDescs = elems;
            il.NumElements = ne;
          } else { il.pInputElementDescs = NULL; il.NumElements = 0; }
          memcpy(buf + body, &il, sizeof il);
        } else if (sub.kind == GFX_PSO_SUB_CACHED_PSO) {
          D3D12_CACHED_PIPELINE_STATE z = {0}; memcpy(buf + body, &z, sizeof z);
        }
        at = sub.next_off;
      }
      D3D12_PIPELINE_STATE_STREAM_DESC host_sd = {sd.SizeInBytes, buf};
      ID3D12PipelineState *pso = NULL;
      HRESULT hr = dev->v->CreatePipelineStateX_MeshOrRT(dev, &host_sd, &IID_ID3D12PipelineState, (void **)&pso);
      for (uint32_t ti = 0; ti < ntemp; ti++) free(temp_allocs[ti]);
      free(buf);
      uint64_t out_va = (XN_SUCCEEDED(hr) && pso) ? com_alloc_proxy(rt, COM_KIND_D3D_PSO, pso, NULL) : 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &out_va, 8);
      if (XN_FAILED(hr)) {
        uint64_t fn = atomic_fetch_add_explicit(&rt->stat_pso_fail, 1, memory_order_relaxed);
        GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
        static pthread_mutex_t pf_mu = PTHREAD_MUTEX_INITIALIZER;
        static struct { char why[96]; uint64_t n; } pf_hist[16];
        static uint32_t pf_kinds = 0;
        pthread_mutex_lock(&pf_mu);
        uint32_t ki = 0;
        for (; ki < pf_kinds; ki++) if (strncmp(pf_hist[ki].why, ref.why, 95) == 0) { pf_hist[ki].n++; break; }
        if (ki == pf_kinds && pf_kinds < 16) {
          snprintf(pf_hist[pf_kinds].why, sizeof pf_hist[pf_kinds].why, "%s", ref.why);
          pf_hist[pf_kinds].n = 1;
          pf_kinds++;
        }
        int dump_hist = (fn == 100 || fn == 2500 || fn == 10000 || fn == 25000);
        if (dump_hist) {
          rt_log("[PSO_FAIL_HIST total=%llu]", (unsigned long long)(fn + 1));
          for (uint32_t i = 0; i < pf_kinds; i++)
            rt_log("  %8llu x %s", (unsigned long long)pf_hist[i].n, pf_hist[i].why);
        }
        pthread_mutex_unlock(&pf_mu);
        if (fn < 16) {
          rt_log("D3D12 Device::CreatePipelineStream(slot=%u bytes=%llu) FAILED 0x%08x (%s: %s)",
                 slot, (unsigned long long)sd.SizeInBytes, (unsigned)hr, ref.where, ref.why);
        }
      } else {
        atomic_fetch_add_explicit(&rt->stat_pso_ok, 1, memory_order_relaxed);
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 11:   // CreateComputePipelineState(this, *desc, riid, **ppv)
    case 62: { // CreateComputePipelineStateX(this, *desc, *ext, flags, riid, **ppv)
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &desc, sizeof desc);
      if (desc.pRootSignature) {
        desc.pRootSignature = (ID3D12RootSignature *)com_unwrap_proxy(rt, (uint64_t)(uintptr_t)desc.pRootSignature, COM_KIND_D3D_RS);
      }
      void *cs_buf = d3d_copy_guest_blob(rt, (uint64_t)(uintptr_t)desc.CS.pShaderBytecode, desc.CS.BytecodeLength);
      if (cs_buf) desc.CS.pShaderBytecode = cs_buf; else { desc.CS.pShaderBytecode = NULL; desc.CS.BytecodeLength = 0; }
      uint64_t ppv_va = (slot == 62) ? d3d_read_stack_u64(rt, g[CPU_RSP], 5) : g[CPU_R9];
      ID3D12PipelineState *pso = NULL;
      HRESULT hr = dev->v->CreateComputePipelineState(dev, &desc, &IID_ID3D12PipelineState, (void **)&pso);
      free(cs_buf);
      uint64_t out_va = (XN_SUCCEEDED(hr) && pso) ? com_alloc_proxy(rt, COM_KIND_D3D_PSO, pso, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      if (XN_FAILED(hr)) {
        atomic_fetch_add_explicit(&rt->stat_pso_fail, 1, memory_order_relaxed);
        GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
        rt_log("D3D12 Device::CreateComputePSO(slot=%u) FAILED 0x%08x (%s: %s)", slot, (unsigned)hr, ref.where, ref.why);
      } else {
        atomic_fetch_add_explicit(&rt->stat_pso_ok, 1, memory_order_relaxed);
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 12: { // CreateCommandList(this, nodeMask, type, alloc, initState, riid, **ppv)
      void *al = com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_D3D_ALLOC);
      void *pso = com_unwrap_proxy(rt, d3d_read_stack_u64(rt, g[CPU_RSP], 4), COM_KIND_D3D_PSO);
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 6);
      GfxXsCommandList *cl = NULL;
      HRESULT hr = dev->v->CreateCommandList(dev, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], al, pso, &IID_ID3D12GraphicsCommandList, (void **)&cl);
      uint64_t out_va = (XN_SUCCEEDED(hr) && cl) ? d3d_wrap_list(rt, cl, &hr) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 73: { // CreateCommandListX(this, *desc16, pAllocator, pInitialState, riid, **ppv)
      // Verified on live retail call site (+0x2478b71): RDX=&desc(16B), R8=pAllocator, R9=pInitialState, [RSP+0x28]=riid, [RSP+0x30]=ppv
      uint32_t raw_desc[4] = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], raw_desc, sizeof raw_desc);
      D3D12XBOX_COMMAND_LIST_DESC ld = {0};
      ld.Type = raw_desc[0];
      ld.Flags = raw_desc[1];
      ld.NodeMask = raw_desc[2];
      ld.pCommandAllocator = com_unwrap_proxy(rt, g[CPU_R8], COM_KIND_D3D_ALLOC);
      ld.pInitialState = com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_D3D_PSO);
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 5);
      GfxXsCommandList *cl = NULL;
      HRESULT hr = dev->v->CreateCommandListX(dev, &ld, &IID_ID3D12GraphicsCommandList, (void **)&cl);
      uint64_t out_va = (XN_SUCCEEDED(hr) && cl) ? d3d_wrap_list(rt, cl, &hr) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      static _Atomic uint32_t clx_log_n = 0;
      uint32_t n = atomic_fetch_add(&clx_log_n, 1);
      if (n < 8 || XN_FAILED(hr)) {
        rt_log("D3D12 Device::CreateCommandListX(type=%u flags=0x%x alloc=%p) -> 0x%08x proxy=0x%llx",
               ld.Type, ld.Flags, ld.pCommandAllocator, (unsigned)hr, (unsigned long long)out_va);
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 13: { // CheckFeatureSupport(this, feature, *data, dataSize)
      uint32_t feat = (uint32_t)g[CPU_RDX];
      uint64_t data_va = g[CPU_R8];
      uint32_t sz = (uint32_t)g[CPU_R9];
      if (!data_va || !sz || sz > 4096) { g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return; }
      uint8_t buf[4096];
      hostRead(hrt, data_va, buf, sz);
      HRESULT hr = dev->v->CheckFeatureSupport(dev, feat, buf, sz);
      if (XN_FAILED(hr)) {
        // Fallback for extended D3D12 options (Options5..Options12, WaveOps, MeshShader, etc.)
        rt_log("D3D12 CheckFeatureSupport(feat=%u, sz=%u) fallback -> S_OK", feat, sz);
        hr = S_OK;
      }
      hostWrite(hrt, data_va, buf, sz);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 14: { // CreateDescriptorHeap(this, *desc, riid, **ppv)
      D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &hd, sizeof hd);
      uint64_t stride = (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ? 16ull : 32ull;
      uint64_t bytes = stride * (uint64_t)hd.NumDescriptors;
      uint64_t ext_va = 0;
      if (rt->xmem_hooks_va && bytes > 0) {
        uint64_t alloc_bytes = bytes;
        if ((hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && alloc_bytes < MEM_PAGE)
          alloc_bytes = MEM_PAGE;
        ext_va = rt_xmem_hook_alloc(rt, alloc_bytes, 0x30804004ull);
        if (ext_va && (hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
          rt_cpm_wait_va(rt, ext_va, alloc_bytes);
          if (memGpuPageAt(rt->mem, ext_va) == MEM_NONE) {
            rt_log("D3D12 Device::CreateDescriptorHeap: ext_va=0x%llx not GPU-mapped; using internal GPU heap",
                   (unsigned long long)ext_va);
            ext_va = 0;
          }
        }
      }
      GfxXsDescHeap *dh = NULL;
      HRESULT hr = ext_va
        ? gfxXsCreateDescHeapAtVa(dev, &hd, ext_va, &IID_ID3D12DescriptorHeap, (void **)&dh)
        : dev->v->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&dh);
      uint64_t out_va = (XN_SUCCEEDED(hr) && dh) ? com_alloc_proxy(rt, COM_KIND_D3D_HEAP, dh, NULL) : 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &out_va, 8);
      rt_log("D3D12 Device::CreateDescriptorHeap(type=%u num=%u flags=0x%x ext_va=0x%llx) -> 0x%08x proxy=0x%llx",
             hd.Type, hd.NumDescriptors, hd.Flags, (unsigned long long)ext_va, (unsigned)hr, (unsigned long long)out_va);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 15: // GetDescriptorHandleIncrementSize(this, type)
      g[CPU_RAX] = dev->v->GetDescriptorHandleIncrementSize(dev, (uint32_t)g[CPU_RDX]); return;

    case 16: { // CreateRootSignature(this, nodeMask, blob, blobLen, riid, **ppv)
      uint64_t blob_va = g[CPU_R8];
      size_t blob_len = (size_t)g[CPU_R9];
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 5);
      void *blob = d3d_copy_guest_blob(rt, blob_va, blob_len);
      ID3D12RootSignature *rs = NULL;
      HRESULT hr = blob ? dev->v->CreateRootSignature(dev, (uint32_t)g[CPU_RDX], blob, blob_len, &IID_ID3D12RootSignature, (void **)&rs) : E_INVALIDARG;
      free(blob);
      uint64_t out_va = (XN_SUCCEEDED(hr) && rs) ? com_alloc_proxy(rt, COM_KIND_D3D_RS, rs, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 17: { // CreateConstantBufferView(this, *desc, cpuHandle)
      D3D12_CONSTANT_BUFFER_VIEW_DESC d = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &d, sizeof d);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R8]};
      dev->v->CreateConstantBufferView(dev, g[CPU_RDX] ? &d : NULL, h);
      g[CPU_RAX] = 0; return;
    }
    case 18: { // CreateShaderResourceView(this, res, *desc, cpuHandle)
      void *res = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      D3D12_SHADER_RESOURCE_VIEW_DESC d = {0};
      if (g[CPU_R8]) hostRead(hrt, g[CPU_R8], &d, sizeof d);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R9]};
      if (rt->exec) execPromoteDsEarlyHw2(rt->exec, 0);
      if (g[CPU_RDX] && !res && g[CPU_R8] && d.ViewDimension != 11u) gfxFailedView(rt->inner_gfx_dev, 0, &d, h, "resource not known");
      else dev->v->CreateShaderResourceView(dev, res, g[CPU_R8] ? &d : NULL, h);
      g[CPU_RAX] = 0; return;
    }
    case 19: { // CreateUnorderedAccessView(this, res, counter, *desc, cpuHandle)
      void *res = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      void *cnt = com_unwrap_proxy(rt, g[CPU_R8], COM_KIND_D3D_RES);
      D3D12_UNORDERED_ACCESS_VIEW_DESC d = {0};
      if (g[CPU_R9]) hostRead(hrt, g[CPU_R9], &d, sizeof d);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {d3d_read_stack_u64(rt, g[CPU_RSP], 4)};
      if (g[CPU_RDX] && !res && g[CPU_R9] && !cnt) gfxFailedView(rt->inner_gfx_dev, 1, &d, h, "resource not known");
      else dev->v->CreateUnorderedAccessView(dev, res, cnt, g[CPU_R9] ? &d : NULL, h);
      g[CPU_RAX] = 0; return;
    }
    case 20: { // CreateRenderTargetView(this, res, *desc, cpuHandle)
      void *res = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      D3D12_RENDER_TARGET_VIEW_DESC d = {0};
      if (g[CPU_R8]) hostRead(hrt, g[CPU_R8], &d, sizeof d);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R9]};
      dev->v->CreateRenderTargetView(dev, res, g[CPU_R8] ? &d : NULL, h);
      g[CPU_RAX] = 0; return;
    }
    case 21: { // CreateDepthStencilView(this, res, *desc, cpuHandle)
      void *res = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      D3D12_DEPTH_STENCIL_VIEW_DESC d = {0};
      if (g[CPU_R8]) hostRead(hrt, g[CPU_R8], &d, sizeof d);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R9]};
      dev->v->CreateDepthStencilView(dev, res, g[CPU_R8] ? &d : NULL, h);
      g[CPU_RAX] = 0; return;
    }
    case 22: { // CreateSampler(this, *desc, cpuHandle)
      D3D12_SAMPLER_DESC d = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &d, sizeof d);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R8]};
      dev->v->CreateSampler(dev, &d, h);
      g[CPU_RAX] = 0; return;
    }
    case 61: { // CreateSamplerX(this, *desc27, cpuHandle)
      uint32_t w[27] = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], w, sizeof w);
      uint32_t mag = w[1], min = w[2], mip = w[3], mode = w[5];
      uint32_t aniso = (mag >= 2u || min >= 2u) ? 1u : 0u;
      uint32_t cmp = w[16], red;
      uint32_t filt = xnSamplerFilter(mag, min, mip, mode, cmp, &red);
      float min_lod = 0.0f, max_lod = 0.0f, bias = 0.0f;
      memcpy(&min_lod, &w[9], 4); memcpy(&max_lod, &w[10], 4); memcpy(&bias, &w[11], 4);
      if (mip == 0u) { min_lod = 0.0f; max_lod = 0.0f; }
      else {
        if (min_lod != min_lod) min_lod = 0.0f;
        if (max_lod != max_lod) max_lod = min_lod;
        if (max_lod < min_lod) max_lod = min_lod;
      }
      if (bias != bias) bias = 0.0f;
      if (bias < -16.0f) bias = -16.0f;
      if (bias > 15.99f) bias = 15.99f;
      xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
      if ((mag >= 2u) != (min >= 2u)) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "sampler: anisotropic in one direction, made so in both", 1, "mag %u min %u mip %u", mag, min, mip);
      if (cmp == 1u) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "sampler: compare Never", 1, "mode %u", mode);
      if (cmp == 8u) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "sampler: compare Always, a compare with it gives Never", 1, "mode %u", mode);
      if (mode > 2u) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "sampler: unknown reduction mode ignored", 1, "mode %u", mode);
      for (int k = 6; k <= 8; k++) if (w[k] < 1u || w[k] > 5u) { xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "sampler: unknown edge mode, made clamp", 1, "axis %d mode %u", k - 6, w[k]); break; }
      D3D12_SAMPLER_DESC d = {0};
      d.Filter = filt;
      d.AddressU = (w[6] >= 1u && w[6] <= 5u) ? w[6] : 3u;
      d.AddressV = (w[7] >= 1u && w[7] <= 5u) ? w[7] : 3u;
      d.AddressW = (w[8] >= 1u && w[8] <= 5u) ? w[8] : 3u;
      d.MipLODBias = bias;
      d.MaxAnisotropy = aniso ? (w[13] < 1u ? 1u : (w[13] > 16u ? 16u : w[13])) : 1u;
      d.ComparisonFunc = (red == 1u) ? cmp : 1u;
      memcpy(&d.BorderColor[0], &w[17], 16);
      d.MinLOD = min_lod;
      d.MaxLOD = max_lod;
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R8]};
      dev->v->CreateSampler(dev, &d, h);
      g[CPU_RAX] = 0; return;
    }
    case 23: { // CopyDescriptors(this, nDst, *dstStarts, *dstSizes, nSrc, *srcStarts, *srcSizes, type)
      uint32_t nd = (uint32_t)g[CPU_RDX];
      uint32_t ns = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      uint64_t ss_va = d3d_read_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t sz_va = d3d_read_stack_u64(rt, g[CPU_RSP], 6);
      uint32_t type = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 7);
      if (nd > 1024 || ns > 1024) {
        uint64_t ov = atomic_fetch_add_explicit(&rt->stat_copy_desc_oversize, 1, memory_order_relaxed);
        if (ov < 8) rt_log("[OVERSIZE_COPY_DESC #%llu] heap-alloc nd=%u ns=%u type=%u f=%llu",
                           (unsigned long long)ov, nd, ns, type,
                           (unsigned long long)atomic_load_explicit(&rt->present_count, memory_order_relaxed));
      }
      if (nd > (1u << 20) || ns > (1u << 20)) { g[CPU_RAX] = 0; return; }
      D3D12_CPU_DESCRIPTOR_HANDLE ds_stk[256], ss_stk[256];
      UINT dsz_stk[256], ssz_stk[256];
      D3D12_CPU_DESCRIPTOR_HANDLE *ds = nd <= 256 ? ds_stk : malloc((size_t)nd * sizeof *ds);
      D3D12_CPU_DESCRIPTOR_HANDLE *ss = ns <= 256 ? ss_stk : malloc((size_t)ns * sizeof *ss);
      UINT *dsz = (nd && g[CPU_R9]) ? (nd <= 256 ? dsz_stk : malloc((size_t)nd * sizeof *dsz)) : NULL;
      UINT *ssz = (ns && sz_va)     ? (ns <= 256 ? ssz_stk : malloc((size_t)ns * sizeof *ssz)) : NULL;
      int ok = (!nd || ds) && (!ns || ss) && (!(nd && g[CPU_R9]) || dsz) && (!(ns && sz_va) || ssz);
      if (ok && nd && g[CPU_R8] && hostRead(hrt, g[CPU_R8], ds, (size_t)nd * 8ull) != 0) ok = 0;
      if (ok && dsz && hostRead(hrt, g[CPU_R9], dsz, (size_t)nd * 4ull) != 0) ok = 0;
      if (ok && ns && ss_va && hostRead(hrt, ss_va, ss, (size_t)ns * 8ull) != 0) ok = 0;
      if (ok && ssz && hostRead(hrt, sz_va, ssz, (size_t)ns * 4ull) != 0) ok = 0;
      if (ok) {
        if (rt->exec) execPromoteDsEarlyHw2(rt->exec, 0);
        dev->v->CopyDescriptors(dev, nd, ds, dsz, ns, ss, ssz, type);
      }
      if (ds != ds_stk) free(ds);
      if (ss != ss_stk) free(ss);
      if (dsz && dsz != dsz_stk) free(dsz);
      if (ssz && ssz != ssz_stk) free(ssz);
      g[CPU_RAX] = 0; return;
    }
    case 24: { // CopyDescriptorsSimple(this, n, dstStart, srcStart, type)
      D3D12_CPU_DESCRIPTOR_HANDLE dst = {g[CPU_R8]}, src = {g[CPU_R9]};
      uint32_t type = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      if (rt->exec) execPromoteDsEarlyHw2(rt->exec, 0);
      dev->v->CopyDescriptorsSimple(dev, (uint32_t)g[CPU_RDX], dst, src, type);
      g[CPU_RAX] = 0; return;
    }

    case 70:   // CreatePlacedShaderResourceView(this, *pResDesc[56B], *pPlacedSrvDesc[64B], destCpuHandle)
    case 71: { // CreatePlacedUnorderedAccessView(this, *pResDesc[56B], *pPlacedUavDesc[64B], destCpuHandle)
      int is_uav = (slot == 71);
      D3D12_RESOURCE_DESC rd = {0};
      uint32_t vd[16] = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &rd, sizeof rd);
      if (g[CPU_R8])  hostRead(hrt, g[CPU_R8], vd, sizeof vd);
      D3D12_CPU_DESCRIPTOR_HANDLE h = {g[CPU_R9]};
      uint64_t gpu_va = ((uint64_t)vd[11] << 32) | (uint64_t)vd[10];
      if (!gpu_va || !rd.Width) {
        if (is_uav) dev->v->CreateUnorderedAccessView(dev, NULL, NULL, (const D3D12_UNORDERED_ACCESS_VIEW_DESC *)vd, h);
        else dev->v->CreateShaderResourceView(dev, NULL, (const D3D12_SHADER_RESOURCE_VIEW_DESC *)vd, h);
        g[CPU_RAX] = 0; return;
      }
      if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        gfxPlacedBufferView(rt->inner_gfx_dev, is_uav, gpu_va, rd.Width, vd, h);
        g[CPU_RAX] = 0; return;
      }
      // Placed texture view: reuse or create a GfxXsResource placed directly at gpu_va in unified memory!
      if (rd.SampleDesc.Count == 0) rd.SampleDesc.Count = 1;
      // Layout 0 resolves to XG's layout from the guest's own flags, before this view's flag edits, so every view of one
      // texture is one layout; pkey.layout, CreatePlacedResourceX/describe() and the RA registration all see that layout.
      xgPlacedViewDesc(is_uav, rd.Dimension, rd.Width, rd.Height, rd.Format, rd.SampleDesc.Count, &rd.Layout, &rd.Flags);
      XnRa *ra = gfxXsDeviceRa(dev);
      XnRaPlacedKey pkey = {
        .va = gpu_va, .bytes = 0,
        .width = (uint32_t)rd.Width, .height = rd.Height,
        .format = rd.Format, .layout = rd.Layout, .flags = rd.Flags,
        .depth = rd.DepthOrArraySize, .mips = rd.MipLevels,
        .dim = (uint8_t)rd.Dimension,
        .samples = (uint8_t)(rd.SampleDesc.Count ? rd.SampleDesc.Count : 1),
        .has_stencil = (uint8_t)(rd.Format == 19u || rd.Format == 20u || rd.Format == 21u || rd.Format == 22u ||
                                 rd.Format == 44u || rd.Format == 45u || rd.Format == 46u || rd.Format == 47u),
      };
      GfxXsResource *res = NULL;
      uint64_t pinned_ra_id = 0, hit_ptr = 0;
      int cache_hit = 0;
      if (ra && xn_ra_placed_lookup_pin(ra, &pkey, &pinned_ra_id, &hit_ptr)) {
        res = (GfxXsResource *)(uintptr_t)hit_ptr;
        res->v->AddRef(res);
        cache_hit = 1;
      }
      if (!res) {
        HRESULT hr = dev->v->CreatePlacedResourceX(dev, gpu_va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&res);
        static _Atomic uint32_t ptex_log_n = 0;
        static _Atomic uint32_t ptex_fail_n = 0;
        if (XN_FAILED(hr)) {
          uint32_t fn = atomic_fetch_add(&ptex_fail_n, 1);
          if (fn < 32) {
            GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
            rt_log("D3D12 Placed%s FAIL #%u (f=%llu va=0x%llx dim=%u %llux%ux%u mips=%u fmt=%u lay=0x%x) 0x%08x (%s: %s)",
                   is_uav ? "UAV" : "SRV", fn,
                   (unsigned long long)atomic_load_explicit(&rt->present_count, memory_order_relaxed),
                   (unsigned long long)gpu_va, rd.Dimension,
                   (unsigned long long)rd.Width, rd.Height, rd.DepthOrArraySize, rd.MipLevels,
                   rd.Format, rd.Layout, (unsigned)hr, ref.where, ref.why);
          }
          gfxFailedView(rt->inner_gfx_dev, is_uav, vd, h, gfxLastRefusal(rt->inner_gfx_dev).why);
          g[CPU_RAX] = 0; return;
        }
        uint32_t ln = atomic_fetch_add(&ptex_log_n, 1);
        if (ln < 16) {
          rt_log("D3D12 Placed%s(va=0x%llx dim=%u %llux%ux%u mips=%u fmt=%u lay=0x%x vfmt=%u vdim=%u swiz=0x%x) -> OK",
                 is_uav ? "UAV" : "SRV", (unsigned long long)gpu_va, rd.Dimension,
                 (unsigned long long)rd.Width, rd.Height, rd.DepthOrArraySize, rd.MipLevels,
                 rd.Format, rd.Layout, vd[0], vd[1], is_uav ? 0u : vd[2]);
        }
        D3D12_RESOURCE_ALLOCATION_INFO rai = {0};
        dev->v->GetResourceAllocationInfo(&rai, dev, 0, 1, &rd);
        pkey.bytes = rai.SizeInBytes ? rai.SizeInBytes : MEM_PAGE;
        uint64_t new_ra_id = gfxXsResourceRaId(res);
        if (ra && new_ra_id) {
          res->v->AddRef(res); // cache holds 1 COM ref so view rows never retire prematurely!
          uint64_t win_id = 0, win_ptr = 0;
          int reg_rc = xn_ra_placed_register(ra, &pkey, new_ra_id, (uint64_t)(uintptr_t)res, &win_id, &win_ptr);
          if (reg_rc == 1) {
            pinned_ra_id = new_ra_id;
          } else if (reg_rc == 0 && win_ptr) {
            res->v->Release(res);
            res->v->Release(res);
            res = (GfxXsResource *)(uintptr_t)win_ptr;
            res->v->AddRef(res);
            pinned_ra_id = win_id;
            cache_hit = 1;
          } else {
            res->v->Release(res);
          }
        }
      }
      // Revive the cached resource while it is pinned and pass the SRV so only the viewed mip levels are uploaded.
      if (cache_hit && res) {
        if (is_uav) gfxXsResourceRevive(res);
        else gfxXsResourceReviveSrv(res, (const D3D12_SHADER_RESOURCE_VIEW_DESC *)vd);
      }
      if (!is_uav && rt->exec) execPromoteDsEarlyHw2(rt->exec, 0);
      if (is_uav) dev->v->CreateUnorderedAccessView(dev, res, NULL, (const D3D12_UNORDERED_ACCESS_VIEW_DESC *)vd, h);
      else dev->v->CreateShaderResourceView(dev, res, (const D3D12_SHADER_RESOURCE_VIEW_DESC *)vd, h);
      if (ra && pinned_ra_id) {
        uint64_t evicted_ptr = xn_ra_placed_unpin(ra, pinned_ra_id);
        if (evicted_ptr) {
          GfxXsResource *ev_res = (GfxXsResource *)(uintptr_t)evicted_ptr;
          ev_res->v->Release(ev_res);
        }
      }
      res->v->Release(res);
      g[CPU_RAX] = 0; return;
    }

    case 27:   // CreateCommittedResource(this, *hp, heapFlags, *desc, initState, *cv, riid, **ppv)
    case 76:   // CommittedX
    case 127: { // CreateCommittedResource3(this, *hp, heapFlags, *desc, initLayout, *cv, *profile, nCast, *castFmts, riid, **ppv)
      D3D12_HEAP_PROPERTIES hp = {0};
      D3D12_RESOURCE_DESC rd = {0};
      D3D12_CLEAR_VALUE cv = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &hp, sizeof hp);
      if (g[CPU_R9])  hostRead(hrt, g[CPU_R9], &rd, sizeof rd);
      uint32_t state = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      uint64_t cv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 5);
      if (cv_va) hostRead(hrt, cv_va, &cv, sizeof cv);
      uint64_t ppv_va = (slot == 127) ? d3d_read_stack_u64(rt, g[CPU_RSP], 10) : d3d_read_stack_u64(rt, g[CPU_RSP], 7);
      GfxXsResource *res = NULL;
      HRESULT hr = dev->v->CreateCommittedResource(dev, &hp, (uint32_t)g[CPU_R8], &rd, state, cv_va ? &cv : NULL, &IID_ID3D12Resource, (void **)&res);
      uint64_t charge = 0, hook_va = 0;
      if (XN_SUCCEEDED(hr) && rt->xmem_hooks_va) {
        D3D12_RESOURCE_ALLOCATION_INFO ai = {0};
        dev->v->GetResourceAllocationInfo(&ai, dev, 0, 1, &rd);
        uint64_t sz = ai.SizeInBytes;
        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
          // Console RDNA2 64KB_D tiled RT footprint (128x128 tile for 32bpp) + 1/256 DCC metadata, 64 KiB aligned.
          uint64_t tw = (rd.Width + 127ull) & ~127ull;
          uint64_t th = ((uint64_t)rd.Height + 127ull) & ~127ull;
          uint64_t base_sz = tw * th * 4ull * (rd.DepthOrArraySize ? rd.DepthOrArraySize : 1u);
          uint64_t dcc_sz = ((base_sz / 256ull) + 0xffffull) & ~0xffffull;
          uint64_t tiled_sz = base_sz + dcc_sz;
          if (tiled_sz > sz) sz = tiled_sz;
        }
        charge = (sz + 0xffffull) & ~0xffffull;
        if (charge > 0) hook_va = rt_xmem_hook_alloc(rt, charge, 0x30808000ull);
      }
      uint64_t out_va = (XN_SUCCEEDED(hr) && res) ? com_alloc_proxy(rt, COM_KIND_D3D_RES, res, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      static _Atomic uint32_t comm_log_n = 0;
      if (XN_FAILED(hr)) {
        GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
        rt_log("D3D12 Device::CreateCommittedResource(slot=%u dim=%u w=%llu h=%u fmt=%u) FAILED 0x%08x (%s: %s)",
               slot, rd.Dimension, (unsigned long long)rd.Width, rd.Height, rd.Format, (unsigned)hr, ref.where, ref.why);
      } else if (atomic_fetch_add(&comm_log_n, 1) < 16) {
        rt_log("D3D12 Device::CreateCommittedResource(slot=%u dim=%u w=%llu h=%u fmt=%u charge=0x%llx hook=0x%llx) -> S_OK proxy=0x%llx",
               slot, rd.Dimension, (unsigned long long)rd.Width, rd.Height, rd.Format,
               (unsigned long long)charge, (unsigned long long)hook_va, (unsigned long long)out_va);
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 28: { // CreateHeap(this, *desc, riid, **ppv)
      D3D12_HEAP_DESC hd = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &hd, sizeof hd);
      ID3D12Heap *hp = NULL;
      HRESULT hr = dev->v->CreateHeap(dev, &hd, &IID_ID3D12Heap, (void **)&hp);
      uint64_t out_va = (XN_SUCCEEDED(hr) && hp) ? com_alloc_proxy(rt, COM_KIND_D3D_MEMHEAP, hp, NULL) : 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 29: { // CreatePlacedResource(this, heap, off, *desc, state, *cv, riid, **ppv)
      void *hp = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_MEMHEAP);
      D3D12_RESOURCE_DESC rd = {0};
      D3D12_CLEAR_VALUE cv = {0};
      if (g[CPU_R9]) hostRead(hrt, g[CPU_R9], &rd, sizeof rd);
      uint32_t state = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      uint64_t cv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 5);
      if (cv_va) hostRead(hrt, cv_va, &cv, sizeof cv);
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 7);
      GfxXsResource *res = NULL;
      HRESULT hr = dev->v->CreatePlacedResource(dev, hp, g[CPU_R8], &rd, state, cv_va ? &cv : NULL, &IID_ID3D12Resource, (void **)&res);
      uint64_t out_va = (XN_SUCCEEDED(hr) && res) ? com_alloc_proxy(rt, COM_KIND_D3D_RES, res, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 44:   // CreatePlacedResourceX(this, gpuVa, *desc, state, *cv, riid, **ppv)
    case 133: { // CreatePlacedResourceX with barrier layout
      uint64_t gpu_va = g[CPU_RDX];
      D3D12_RESOURCE_DESC rd = {0};
      D3D12_CLEAR_VALUE cv = {0};
      if (g[CPU_R8]) hostRead(hrt, g[CPU_R8], &rd, sizeof rd);
      uint32_t state = (uint32_t)g[CPU_R9];
      uint64_t cv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      if (cv_va) hostRead(hrt, cv_va, &cv, sizeof cv);
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 6);
      GfxXsResource *res = NULL;
      HRESULT hr = dev->v->CreatePlacedResourceX(dev, gpu_va, &rd, state, cv_va ? &cv : NULL, &IID_ID3D12Resource, (void **)&res);
      uint64_t out_va = (XN_SUCCEEDED(hr) && res) ? com_alloc_proxy(rt, COM_KIND_D3D_RES, res, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      if (XN_FAILED(hr)) {
        GfxRefusal ref = gfxLastRefusal(rt->inner_gfx_dev);
        rt_log("D3D12 Device::CreatePlacedResourceX(slot=%u va=0x%llx dim=%u w=%llu h=%u fmt=%u) FAILED 0x%08x (%s: %s)",
               slot, (unsigned long long)gpu_va, rd.Dimension, (unsigned long long)rd.Width, rd.Height, rd.Format, (unsigned)hr, ref.where, ref.why);
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 34: case 35: case 37: case 40: // MakeResident, Evict, GetDeviceRemovedReason, SetStablePowerState
    case 68: case 69: case 74: case 75: // ConsoleQuery, ConsoleSetting, RegisterPagePool, UnregisterPagePool
      g[CPU_RAX] = 0; return;

    case 36: { // CreateFence(this, initVal, flags, riid, **ppv)
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      GfxXsFence *f = NULL;
      HRESULT hr = dev->v->CreateFence(dev, g[CPU_RDX], (uint32_t)g[CPU_R8], &IID_ID3D12Fence, (void **)&f);
      uint64_t out_va = (XN_SUCCEEDED(hr) && f) ? com_alloc_proxy(rt, COM_KIND_D3D_FENCE, f, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 38: { // GetCopyableFootprints(this, *desc, first, num, baseOff, *layouts, *numRows, *rowSizes, *total)
      D3D12_RESOURCE_DESC rd = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &rd, sizeof rd);
      uint32_t first = (uint32_t)g[CPU_R8], num = (uint32_t)g[CPU_R9];
      uint64_t base_off = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      uint64_t lay_va = d3d_read_stack_u64(rt, g[CPU_RSP], 5);
      uint64_t nr_va  = d3d_read_stack_u64(rt, g[CPU_RSP], 6);
      uint64_t rs_va  = d3d_read_stack_u64(rt, g[CPU_RSP], 7);
      uint64_t tot_va = d3d_read_stack_u64(rt, g[CPU_RSP], 8);
      if (num > 256) num = 256;
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT lay[256];
      UINT nr[256]; UINT64 rs[256], tot = 0;
      dev->v->GetCopyableFootprints(dev, &rd, first, num, base_off, lay_va ? lay : NULL, nr_va ? nr : NULL, rs_va ? rs : NULL, tot_va ? &tot : NULL);
      if (lay_va && num) hostWrite(hrt, lay_va, lay, num * sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT));
      if (nr_va && num)  hostWrite(hrt, nr_va, nr, num * sizeof(UINT));
      if (rs_va && num)  hostWrite(hrt, rs_va, rs, num * sizeof(UINT64));
      if (tot_va)        hostWrite(hrt, tot_va, &tot, sizeof(UINT64));
      g[CPU_RAX] = 0; return;
    }

    case 39: { // CreateQueryHeap(this, *desc, riid, **ppv)
      uint32_t qd[3] = {0};   // D3D12_QUERY_HEAP_DESC: Type, Count, NodeMask
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], qd, sizeof qd);
      IUnknown *qh = NULL;
      HRESULT hr = dev->v->CreateQueryHeap(dev, qd, &IID_IUnknown, (void **)&qh);
      uint64_t out_va = (XN_SUCCEEDED(hr) && qh) ? com_alloc_proxy(rt, COM_KIND_D3D_QHEAP, qh, NULL) : 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 41: { // CreateCommandSignature(this, *desc, rs, riid, **ppv)
      D3D12_COMMAND_SIGNATURE_DESC csd = {0};
      if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &csd, sizeof csd);
      D3D12_INDIRECT_ARGUMENT_DESC args[16];
      if (csd.NumArgumentDescs > 0 && csd.pArgumentDescs) {
        uint32_t na = csd.NumArgumentDescs > 16 ? 16 : csd.NumArgumentDescs;
        hostRead(hrt, (uint64_t)(uintptr_t)csd.pArgumentDescs, args, na * sizeof(D3D12_INDIRECT_ARGUMENT_DESC));
        csd.pArgumentDescs = args; csd.NumArgumentDescs = na;
      } else { csd.pArgumentDescs = NULL; csd.NumArgumentDescs = 0; }
      void *rs = com_unwrap_proxy(rt, g[CPU_R8], COM_KIND_D3D_RS);
      uint64_t ppv_va = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      ID3D12CommandSignature *cs = NULL;
      HRESULT hr = dev->v->CreateCommandSignature(dev, &csd, rs, &IID_ID3D12CommandSignature, (void **)&cs);
      uint64_t out_va = (XN_SUCCEEDED(hr) && cs) ? com_alloc_proxy(rt, COM_KIND_D3D_CMDSIG, cs, NULL) : 0;
      if (ppv_va) hostWrite(hrt, ppv_va, &out_va, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }

    case 78: { // SetFrameIntervalX(this, output@RDX, intervalUs@R8, periodInIntervals@R9, flags@stack[4])
      uint32_t interval_us = (uint32_t)g[CPU_R8];
      uint32_t period = (uint32_t)g[CPU_R9];
      uint64_t stk_flags = 0;
      if (g[CPU_RSP] > UINT64_MAX - 0x28ull ||
          hostRead(hrt, g[CPU_RSP] + 0x28ull, &stk_flags, 8) != 0) {
        rt_log("D3D12 Device::SetFrameIntervalX: unreadable stack flags -> E_INVALIDARG");
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint32_t flags = (uint32_t)stk_flags;
      if (interval_us > 0u && period > 0u && (flags & ~GFX_FRAME_INTERVAL_KNOWN_MASK) == 0u) {
        rt->frame_interval_us = interval_us;
      }
      char unimpl[256] = "";
      uint32_t hr = gfxFramePacerSetInterval(&rt->pacer, interval_us, period, flags,
                                             g[CPU_RDX] != 0ull, unimpl, sizeof unimpl);
      if (unimpl[0]) rt_log("[F12b UNIMPL] %s", unimpl);
      if (gfxPacingRecordSetInterval(&rt->pacing_table, interval_us, period, flags, g[CPU_RDX] != 0ull)) {
        rt_log("D3D12 Device::SetFrameIntervalX(us=%u period=%u flags=0x%x out=%d) -> 0x%x",
               interval_us, period, flags, g[CPU_RDX] != 0ull, hr);
      }
      g[CPU_RAX] = (uint64_t)hr; return;
    }
    case 79: { // ScheduleFrameEventX(this, type@RDX, offsetUs@R8, *ancillary@R9, flags@stack[4])
      uint32_t ev_type = (uint32_t)g[CPU_RDX];
      uint32_t offset_us = (uint32_t)g[CPU_R8];
      uint64_t ancil_va = g[CPU_R9];
      uint32_t ancil_cnt = 0;
      if (ancil_va && hostRead(hrt, ancil_va, &ancil_cnt, 4) != 0) {
        rt_log("D3D12 Device::ScheduleFrameEventX: unreadable ancillary ptr -> E_INVALIDARG");
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint64_t stk_flags = 0;
      if (g[CPU_RSP] > UINT64_MAX - 0x28ull ||
          hostRead(hrt, g[CPU_RSP] + 0x28ull, &stk_flags, 8) != 0) {
        rt_log("D3D12 Device::ScheduleFrameEventX: unreadable stack flags -> E_INVALIDARG");
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint32_t flags = (uint32_t)stk_flags;
      char unimpl[256] = "";
      uint32_t hr = gfxFramePacerScheduleEvent(&rt->pacer, ev_type, offset_us,
                                               ancil_va != 0ull, ancil_cnt, flags,
                                               unimpl, sizeof unimpl);
      if (unimpl[0]) rt_log("[F12b UNIMPL] %s", unimpl);
      if (gfxPacingRecordScheduleEvent(&rt->pacing_table, ev_type, offset_us,
                                       ancil_va != 0ull, ancil_cnt, flags)) {
        rt_log("D3D12 Device::ScheduleFrameEventX(type=%u off=%u ancil=%d(%u) flags=0x%x) -> 0x%x",
               ev_type, offset_us, ancil_va != 0ull, ancil_cnt, flags, hr);
      }
      g[CPU_RAX] = (uint64_t)hr; return;
    }
    case 80: { // WaitFrameEventX(this, type@RDX, timeoutMs@R8, *ancillary@R9, flags@stack[4], *token@stack[5])
      uint32_t ev_type = (uint32_t)g[CPU_RDX];
      uint32_t timeout_ms = (uint32_t)g[CPU_R8];
      uint64_t ancil_va = g[CPU_R9];
      uint32_t ancil_cnt = 0;
      if (ancil_va && hostRead(hrt, ancil_va, &ancil_cnt, 4) != 0) {
        rt_log("D3D12 Device::WaitFrameEventX: unreadable ancillary ptr -> E_INVALIDARG");
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint64_t stk[2] = {0, 0};
      if (g[CPU_RSP] > UINT64_MAX - 0x38ull ||
          hostRead(hrt, g[CPU_RSP] + 0x28ull, stk, sizeof stk) != 0) {
        rt_log("D3D12 Device::WaitFrameEventX: unreadable stack args -> E_INVALIDARG");
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint32_t flags = (uint32_t)stk[0];
      uint64_t tok_va = stk[1];
      uint64_t tok = 0ull;
      if (tok_va) {
        if (hostRead(hrt, tok_va, &tok, 8) != 0) {
          rt_log("D3D12 Device::WaitFrameEventX: unreadable *pToken -> E_INVALIDARG");
          g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
        }
        // Probe *pToken writability BEFORE minting an ORIGIN token (no value mutation on probe).
        if (ev_type == GFX_FRAME_EVENT_ORIGIN && hostWrite(hrt, tok_va, &tok, 8) != 0) {
          rt_log("D3D12 Device::WaitFrameEventX: unwritable *pToken -> E_INVALIDARG");
          g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
        }
      }
      uint64_t tok_in = tok;
      if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
          (rt->exec && execIsDead(rt->exec))) {
        gfxFramePacerShutdown(&rt->pacer);
      }
      int tok_written = 0;
      char unimpl[256] = "";
      uint32_t hr = gfxFramePacerWaitEvent(&rt->pacer, ev_type, timeout_ms,
                                           ancil_va != 0ull, ancil_cnt, flags,
                                           tok_va != 0ull, &tok, &tok_written, unimpl, sizeof unimpl);
      if (unimpl[0]) rt_log("[F12b UNIMPL] %s", unimpl);
      if (tok_written && tok_va) {
        if (hostWrite(hrt, tok_va, &tok, 8) != 0) {
          rt_log("D3D12 Device::WaitFrameEventX: failed writing *pToken -> E_INVALIDARG");
          hr = (uint32_t)E_INVALIDARG;
        } else {
          atomic_store_explicit(&rt->frame_token, tok, memory_order_relaxed);
        }
      }
      if (gfxPacingRecordWaitEvent(&rt->pacing_table, ev_type, timeout_ms,
                                   ancil_va != 0ull, ancil_cnt, flags, tok_va != 0ull)) {
        rt_log("D3D12 Device::WaitFrameEventX(type=%u timeout=%u ancil=%d(%u) flags=0x%x tok_in=%llu tok_out=%llu) -> 0x%x",
               ev_type, timeout_ms, ancil_va != 0ull, ancil_cnt, flags,
               (unsigned long long)tok_in, (unsigned long long)tok, hr);
      }
      g[CPU_RAX] = (uint64_t)hr; return;
    }
    case 81: { // GetFrameStatisticsX(this, token, types, *count, *statistics): none kept -> S_FALSE, count=0
      uint32_t none = 0;
      if (g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &none, 4);
      g[CPU_RAX] = 1; return;
    }

    default:
      d3d_log_unimpl(rt, ctx, "ID3D12Device11_XS", slot);
      g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
  }
}

// ---- ID3D12CommandQueue_XS (64 slots) ----
static float fp16_to_f32(uint16_t h) {
  uint32_t s = (uint32_t)(h >> 15) << 31;
  uint32_t e = (h >> 10) & 0x1fu;
  uint32_t m = h & 0x3ffu;
  uint32_t bits = (e == 0) ? (s | (m ? (m << 13) : 0)) : (e == 31) ? (s | 0x7f800000u | (m << 13)) : (s | ((e + 112u) << 23) | (m << 13));
  float f = 0.0f; memcpy(&f, &bits, 4); return f;
}

typedef struct {
  const char *dir;
  uint32_t count;
} PassDumpCtx;

// "set PASS_DUMP <n>" in a control script: the next frame's targets and compute textures as raw rows, into <XNATIVE_DUMP_PASSES>/<n>.
static void pass_dump_raw_cb(void *vctx, const ExecPassSnap *s, const void *pixels) {
  PassDumpCtx *ctx = vctx;
  char path[700];
  snprintf(path, sizeof path, "%s/%04u_%s_tex%u_%ux%u_mtl%u_bpp%u.raw", ctx->dir, ctx->count++, s->tag, s->tex, s->width, s->height, s->mtl_format, s->bpp);
  FILE *f = fopen(path, "wb");
  if (!f) return;
  fwrite(pixels, 1, (size_t)s->image_bytes, f);
  fclose(f);
}
static void pass_dump_live(XnRuntime *rt, uint64_t fno) {
  static uint32_t done, step, bad_seen;
  uint32_t ask = __atomic_load_n(&g_pd_ask, __ATOMIC_RELAXED);
  const uint32_t bad = __atomic_load_n(&g_xn_colour_bad, __ATOMIC_RELAXED);
  if (ask == done && bad != bad_seen && g_pd_bad) { g_pd_bad--; ask = done + 1; __atomic_store_n(&g_pd_ask, ask, __ATOMIC_RELAXED); }
  if (!step) bad_seen = bad;
  if (ask == done || !ask) return;
  const char *root = getenv("XNATIVE_DUMP_PASSES");
  if (!root || !*root) { done = ask; rt_log("[PASS_DUMP] set XNATIVE_DUMP_PASSES to a folder first"); return; }
  if (step < 6) {   // lists recorded from now on have the marks; the frames in flight do not
    atomic_store_explicit(&g_exec_snap_marks, 1u, memory_order_relaxed);
    step++;
  } else if (step == 6) {
    if (execPassDumpBegin(rt->exec)) step++;
  } else {
    char dir[600];
    snprintf(dir, sizeof dir, "%s/%u", root, ask);
    mkdir(root, 0755); mkdir(dir, 0755);
    PassDumpCtx c = {.dir = dir};
    execPassDumpEnd(rt->exec, pass_dump_raw_cb, &c);
    atomic_store_explicit(&g_exec_snap_marks, 0u, memory_order_relaxed);
    step = 0; done = ask;
    rt_log("[PASS_DUMP] %u ready: %u textures of frame #%llu in %s", ask, c.count, (unsigned long long)fno, dir);
  }
}

// "set TWICE <n>" in a control script (src/exec/xn_pass_twice.inc).
static void pass_twice_live(XnRuntime *rt) {
  static uint32_t done, since, turn; static int running;
  // TWICE_AUTO n: a script stands still while a drive is played, so ask by ourselves n pictures after the last answer, in turns of arm, kind and every.
  static const uint8_t turns[][3] = {{1, 1, 1}, {1, 2, 1}, {4, 1, 1}, {1, 1, 1}, {1, 2, 2}, {2, 0, 1}, {4, 1, 1}, {1, 1, 1}, {1, 2, 3}, {4, 1, 1}, {1, 1, 1}, {1, 2, 1}, {5, 0, 1}};
  // TWICE_TURNS 1: only the ground in two steps, with its planted fault now and then; 2: mostly passes without colours (shadow maps).
  static const uint8_t ground[][3] = {{4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {5, 0, 1}}, flat[][3] = {{1, 2, 1}, {1, 2, 2}, {1, 2, 3}, {1, 1, 1}, {1, 2, 4}, {1, 2, 5}, {2, 2, 1}};
  const uint32_t aut = __atomic_load_n(&g_xn_twice_auto, __ATOMIC_RELAXED), which = __atomic_load_n(&g_xn_twice_turns, __ATOMIC_RELAXED);
  if (!aut || running) since = 0;
  else if (++since >= aut) {
    const uint8_t *t = which == 1u ? ground[turn % (sizeof ground / sizeof *ground)] : which == 2u ? flat[turn % (sizeof flat / sizeof *flat)] : turns[turn % (sizeof turns / sizeof *turns)]; turn++;
    __atomic_store_n(&g_xn_twice_arm, t[0], __ATOMIC_RELAXED); __atomic_store_n(&g_xn_twice_kind, t[1], __ATOMIC_RELAXED); __atomic_store_n(&g_xn_twice_every, t[2], __ATOMIC_RELAXED);
    __atomic_store_n(&g_tw_req, done + 1, __ATOMIC_RELAXED);
  }
  const uint32_t ask = __atomic_load_n(&g_tw_req, __ATOMIC_RELAXED);
  if (running) {
    execPassTwiceEnd(rt->exec);
    running = 0;
  } else if (ask && ask != done && execPassTwiceBegin(rt->exec, ask)) { running = 1; done = ask; }
}

// PresentX reads its planes' exec twins outside any command list, so nothing else tells coherence about
// that use. With XNATIVE_COH_RETIRE_CPU_TAKEN on, a plane the guest CPU wrote while it was GPU-idle may be retired (its
// CPU stores parked, not uploaded): name it as a writable GPU use first, as gfx_cmdlist.c syncTex does for copies /
// render targets / clears. Coherence revives it and hands the pending upload to exec MAINT, which PRESENT2 (enqueued
// next) waits for. A hot plane with nothing pending is O(1).
// The coherence TexId is resolved from the exec handle: gfxXsResourceRaId is the RA surface id, another namespace. The
// handle -> TexId memo is re-proved on every use (a reused id names another handle). Callers hold present_submit_mu.
#define PRESENT_SYNC_WRITABLE 0x80000000u   // = GFX_SYNC_TEX_WRITABLE (gfx_cmdlist.c) = SYNC_ONE_WRITABLE_USE (coherence.rs)
static void present_sync_emit_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintUpload((Exec *)ctx, jobs, n);
}
static TexId present_plane_tex_id(Tex *tex, ExecHandle h) {
  static struct { ExecHandle h; TexId id; } memo[8];
  static uint32_t next;
  const struct XnRa *ra = (const struct XnRa *)texRa(tex);
  XnCohTwinInfo ti;
  if (!ra || !h) return 0;
  for (uint32_t i = 0; i < 8u; i++)
    if (memo[i].h == h && memo[i].id) {
      if (xn_coh_twin_info(ra, memo[i].id, &ti) && ti.handle == h) return memo[i].id;
      memo[i].h = 0;
      break;
    }
  uint32_t fl = 0;
  if (!texTwinInfoH(tex, 0, h, &ti, &fl) || (fl & (TEX_HS_REMOVED | TEX_HS_GONE))) return 0;
  const TexId id = texAt(tex, ti.va);
  if (!id || !xn_coh_twin_info(ra, id, &ti) || ti.handle != h) return 0;   // another storage is current at its address
  memo[next].h = h; memo[next].id = id;
  next = (next + 1u) % 8u;
  return id;
}
static void present_sync_planes(XnRuntime *rt, void *const *plane_res, uint32_t n) {
  if (!rt->tex || !rt->exec) return;
  for (uint32_t p = 0; p < n; p++) {
    const ExecHandle h = plane_res[p] ? gfxXsResourceTex(plane_res[p], NULL, NULL, NULL) : 0;
    if (!h) continue;
    const TexId id = present_plane_tex_id(rt->tex, h);
    if (id) {
      (void)texSyncOneMipsCause(rt->tex, id | PRESENT_SYNC_WRITABLE, UINT32_MAX, TEX_REVIVE_BRIDGE, present_sync_emit_cb, rt->exec);
      continue;
    }
    // No id by handle: revive through the resource's own id (un-parks it; its CPU parts settle at the next submit's sync).
    gfxXsResourceRevive(plane_res[p]);
    static int said;
    if (!said++) rt_log("[PRESENT_SYNC] plane %u: no TexId for exec handle %u, revived only", p, (unsigned)h);
  }
}

// hdr10: the plane holds PQ values; the PNG gets what an SDR screen would show of it, everything above white cut off.
static void dump_write(XnRuntime *rt, uint64_t fno, uint32_t plane_idx, uint32_t tex, uint32_t w, uint32_t h, uint32_t fmt, int hdr10, uint8_t *raw, uint8_t *rgba, uint64_t fast) {   // fast: 0, or the 3D frame + 1
  uint64_t nz = 0, above = 0; uint32_t max_rgb = 0;
  uint32_t paper = hdr10 ? __atomic_load_n(&g_xn_hdr_paper, __ATOMIC_RELAXED) : 0u;
  if (hdr10 && !paper) paper = xnHdrPaperStart(getenv("XNATIVE_HDR_PAPER_WHITE"));
  const uint32_t word = xnHdrWord(paper, hdr10 ? XN_HDR_GAMMA : 0u); const float white = (float)paper;
  size_t npix = (size_t)w * (size_t)h;
  for (size_t i = 0; i < npix; i++) {
    uint8_t r = 0, g = 0, b = 0, a = 255;
    if (fmt == 87 || fmt == 91 || fmt == 90) { // BGRA8
      b = raw[i*4+0]; g = raw[i*4+1]; r = raw[i*4+2]; a = 255;
    } else if (fmt == 24) { // R10G10B10A2
      uint32_t p = 0; memcpy(&p, raw + i*4, 4);
      r = (uint8_t)(((p >>  0) & 0x3ffu) >> 2);
      g = (uint8_t)(((p >> 10) & 0x3ffu) >> 2);
      b = (uint8_t)(((p >> 20) & 0x3ffu) >> 2);
      a = 255;
      if (hdr10) {
        const float pq[3] = {(float)(p & 0x3ffu) / 1023.0f, (float)((p >> 10) & 0x3ffu) / 1023.0f, (float)((p >> 20) & 0x3ffu) / 1023.0f};
        float o[3];
        xnHdrPixel(pq, word, o);
        for (int k = 0; k < 3; k++) o[k] = o[k] < 0.0f ? 0.0f : o[k] > 1.0f ? 1.0f : o[k];
        r = (uint8_t)(o[0] * 255.0f + 0.5f); g = (uint8_t)(o[1] * 255.0f + 0.5f); b = (uint8_t)(o[2] * 255.0f + 0.5f);
        if (o[0] >= 1.0f || o[1] >= 1.0f || o[2] >= 1.0f) above++;
      }
    } else if (fmt == 10) { // RGBA16F
      uint16_t hw[4]; memcpy(hw, raw + i*8, 8);
      float fr = fp16_to_f32(hw[0]), fg = fp16_to_f32(hw[1]), fb = fp16_to_f32(hw[2]);
      if (fr < 0) fr = 0; if (fr > 1) fr = 1;
      if (fg < 0) fg = 0; if (fg > 1) fg = 1;
      if (fb < 0) fb = 0; if (fb > 1) fb = 1;
      r = (uint8_t)(fr * 255.0f + 0.5f); g = (uint8_t)(fg * 255.0f + 0.5f); b = (uint8_t)(fb * 255.0f + 0.5f); a = 255;
    } else { // RGBA8 default
      r = raw[i*4+0]; g = raw[i*4+1]; b = raw[i*4+2]; a = 255;
    }
    rgba[i*4+0] = r; rgba[i*4+1] = g; rgba[i*4+2] = b; rgba[i*4+3] = a;
    if (r || g || b) nz++;
    if (r > max_rgb) max_rgb = r;
    if (g > max_rgb) max_rgb = g;
    if (b > max_rgb) max_rgb = b;
  }
  char path[640];
  if (fast) snprintf(path, sizeof path, "%s/f3d_%06llu_p%u.jpg", rt->dump_frames_dir, (unsigned long long)(fast - 1u), plane_idx);
  else snprintf(path, sizeof path, "%s/frame_%05llu_p%u.png", rt->dump_frames_dir, (unsigned long long)fno, plane_idx);
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, rgba, npix * 4u, NULL);
  CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4u, cs, kCGBitmapByteOrderDefault | kCGImageAlphaLast, prov, NULL, false, kCGRenderingIntentDefault);
  if (img) {
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, fast ? CFSTR("public.jpeg") : CFSTR("public.png"), 1, NULL);
    if (dst) {
      CGImageDestinationAddImage(dst, img, NULL);
      CGImageDestinationFinalize(dst);
      CFRelease(dst);
    }
    CGImageRelease(img);
  }
  CGDataProviderRelease(prov);
  CGColorSpaceRelease(cs);
  rt_log("DUMPED %s (tex=%u %ux%u fmt=%u nz=%llu/%zu max=%u)", path, tex, w, h, fmt, (unsigned long long)nz, npix, max_rgb);
  if (hdr10) rt_log("[HDR] frame #%llu: %.2f%% of the scene is as bright as white (%.0f nits) or brighter", (unsigned long long)fno, 100.0 * (double)above / (double)npix, (double)white);
  free(raw); free(rgba);
}
static void dump_present_resource_png(XnRuntime *rt, uint64_t fno, uint32_t plane_idx, void *xs_res, int hdr10) {
  uint32_t w = 0, h = 0, fmt = 0;
  ExecHandle tex = gfxXsResourceTex(xs_res, &w, &h, &fmt);
  if (!tex || !w || !h || w > 8192 || h > 8192) return;
  size_t bpp = (fmt == 10 || fmt == 11) ? 8u : 4u;
  size_t raw_sz = (size_t)w * (size_t)h * bpp;
  uint8_t *raw = malloc(raw_sz);
  uint8_t *rgba = malloc((size_t)w * (size_t)h * 4u);
  if (!raw || !rgba) { free(raw); free(rgba); return; }
  // Do NOT call execDrain() here: async compute queues may have a future-frame WAIT_LABEL held
  // until after PresentX returns, which would trip execDrain's 2s missing-signal fault.
  // execReadTexture() runs on LANE (after all unheld prior arrivals) and waits for committed GPU work.
  uint32_t region[6] = {0, 0, 0, w, h, 1};
  int ok = execReadTexture(rt->exec, tex, 0, 0, region, raw, raw_sz);
  if (!ok) {
    rt_log("PresentX dump frame #%llu plane %u (%ux%u fmt=%u) execReadTexture failed", (unsigned long long)fno, plane_idx, w, h, fmt);
    free(raw); free(rgba); return;
  }
  // XNATIVE_DUMP_FAST=1: a JPEG, made beside the game, so that a long row of pictures hardly slows a drive down. The read itself still waits for the GPU.
  static int fast = -1; static dispatch_semaphore_t room; static dispatch_queue_t q;
  if (fast < 0) {
    const char *v = getenv("XNATIVE_DUMP_FAST");
    room = dispatch_semaphore_create(32); q = dispatch_queue_create("xnative.dump", DISPATCH_QUEUE_CONCURRENT);
    fast = v && *v == '1';
  }
  const uint32_t texid = (uint32_t)tex;
  if (fast) {
    const uint64_t f3d = xnProf3dFrame() + 1u;
    dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);   // at most 32 pictures in memory
    dispatch_async(q, ^{ @autoreleasepool { dump_write(rt, fno, plane_idx, texid, w, h, fmt, hdr10, raw, rgba, f3d); } dispatch_semaphore_signal(room); });
    return;
  }
  dump_write(rt, fno, plane_idx, texid, w, h, fmt, hdr10, raw, rgba, 0);
}

static void rt_exit_after_capture_v2_headless(XnRuntime *rt, int exit_rc) {
  if (!rt) _exit(exit_rc);
  int final_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
  if (final_rc == 0) final_rc = exit_rc;
  (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
  rt_drain_and_detach_present(rt);
  rt_flush_front_counters(rt, final_rc ? "capture-v2-fail" : "capture-v2", 1);
  rt_destroy_thumb(rt);
  g_wasapi.started = 0;
  wasapi_out_stop();
  if (rt->exec) execCacheFlush(rt->exec);
  rt_exit_drain("capture-v2 exit", XN_EXIT_DRAIN_MS);
  fflush(stderr); fflush(stdout);
  _exit(final_rc);
}

static int rt_capture_v2_publish_staging(const char *staging_dir, const char *target_dir) {
  if (!staging_dir || !target_dir) { errno = EINVAL; return -1; }
  char parent[PATH_MAX];
  int pn = snprintf(parent, sizeof parent, "%s", target_dir);
  if (pn <= 0 || (size_t)pn >= sizeof parent) { errno = ENAMETOOLONG; return -1; }
  char *sl = strrchr(parent, '/');
  if (!sl) { errno = EINVAL; return -1; }
  if (sl == parent) parent[1] = '\0';
  else *sl = '\0';
  int dfd = open(parent, O_RDONLY | O_DIRECTORY);
  if (dfd < 0) return -1;
  if (rename(staging_dir, target_dir) != 0) {
    int rerr = errno;
    close(dfd);
    errno = rerr;
    return -1;
  }
  int fs_rc = fsync(dfd);
  int fs_err = errno;
  close(dfd);
  if (fs_rc != 0) {
    (void)rename(target_dir, staging_dir);
    errno = fs_err;
    return -1;
  }
  return 0;
}

static void com_dispatch_d3d_queue(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  if (d3d_slot_trap(rt, ctx, kind, slot)) return;
  (void)kind;
  GfxXsQueue *q = (GfxXsQueue *)host_ptr;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);

  if (slot == 20) { // GetDesc(ret, This)
    uint64_t ret_va = g[CPU_RCX];
    D3D12_COMMAND_QUEUE_DESC d = {0};
    q->v->GetDesc(q, &d);
    if (ret_va) hostWrite(hrt, ret_va, &d, sizeof d);
    g[CPU_RAX] = ret_va; return;
  }

  switch (slot) {
    case 0:
      if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
      q->v->AddRef(q); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
    case 1: g[CPU_RAX] = q->v->AddRef(q); return;
    case 2: { uint32_t rc = q->v->Release(q); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
    case 4: case 5: case 6: g[CPU_RAX] = 0; return;
    case 7: // GetDevice
      if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(hrt, g[CPU_R8], &rt->guest_d3d_dev_va, 8); }
      g[CPU_RAX] = 0; return;
    case 10:   // ExecuteCommandLists(this, n, **lists)
    case 35: { // ExecuteCommandListsX(this, n, **lists, token, flags)
      uint32_t n = (uint32_t)g[CPU_RDX];
      if (n > 256) n = 256;
      uint64_t gvas[256];
      uint64_t list_gvas[256];
      void *lists[256];
      uint32_t pin_idx[256];
      uint32_t valid = 0;
      if (n && g[CPU_R8]) {
        hostRead(hrt, g[CPU_R8], gvas, n * 8ull);
        for (uint32_t i = 0; i < n; i++) {
          uint32_t pidx = UINT32_MAX;
          void *cl = com_unwrap_proxy_pin(rt, gvas[i], COM_KIND_D3D_LIST, &pidx);
          if (cl) {
            ((GfxXsCommandList *)cl)->v->AddRef(cl);
            pin_idx[valid] = pidx;
            list_gvas[valid] = gvas[i];
            lists[valid++] = cl;
          } else {
            xnAlarmBad(XN_ALARM_CALL_SKIPPED, "ExecuteCommandLists, unknown list", 1, "list %u of %u, 0x%llx", i, n, (unsigned long long)gvas[i]);
          }
        }
      }
      if (valid) {
        // Reserve FIFO order on queue `q` BEFORE unlocked PSO pre-wait so concurrent Signal/Wait/
        // CopyPageMappingsBatchX/PresentX on the same queue cannot overtake this batch, while
        // waiting strictly outside cap_v2_rwlock so PresentX capture-gate writers never stall.
        // Note: full COM thunk lifetime (including proxy pin/unpin) is bracketed by
        // rt_pso_exec_enter/leave in com_slot_trampoline.
        uint64_t qturn = gfxQueueOrderReserveXs(q);
        void *inner_lists[256];
        gfxQueueUnwrapListsXs(valid, lists, inner_lists);
        GfxPsoPreWait pso_pw;
        int pso_pw_rc = gfxQueuePreWaitPsos(q->inner, valid, inner_lists, &pso_pw);
        gfxQueueOrderWaitXs(q, qturn);
        int cap_h = rt_cap_v2_submit_enter(rt);
        int track_refusal_flush = 0;
        if (pso_pw_rc > 0) {
          atomic_fetch_add_explicit(&rt->stat_exec_lists, valid, memory_order_relaxed);
          q->v->ExecuteCommandLists(q, valid, lists);
        } else {
          gfxQueueClearPendingWaitsXs(valid, lists);
          // Gate & pin refusal admission BEFORE committing gfxQueueRefusePreWaitTimeout so
          // teardown drain can neither miss a committed refusal nor race post-order_turn flush.
          track_refusal_flush = rt_pso_refusal_flush_try_begin(rt);
          if (track_refusal_flush) {
            gfxQueueRefusePreWaitTimeout(q->inner, valid, inner_lists, &pso_pw);
          }
        }
        rt_cap_v2_submit_leave(rt, cap_h);
        gfxQueueOrderReleaseXs(q, qturn);
        if (pso_pw_rc > 0 || track_refusal_flush) {
          gfxQueuePreWaitFlushLogs(q->inner, &pso_pw);
          if (track_refusal_flush) rt_pso_refusal_flush_end(rt);
        } else {
          // Release all held PSO refs, items_heap, and logs.extra on closed-gate rejection.
          gfxQueuePreWaitDiscard(&pso_pw);
        }
        for (uint32_t i = 0; i < valid; i++) {
          uint32_t rc = ((GfxXsCommandList *)lists[i])->v->Release(lists[i]);
          com_unpin_proxy(rt, pin_idx[i]);
          if (rc == 0) {
            gfxSplitBarrierCloseList(&rt->split_tracker, &rt->console_state, list_gvas[i]);   // the address can come back
            com_release_proxy(rt, list_gvas[i]);
          }
        }
      }
      g[CPU_RAX] = 0; return;
    }
    case 11: case 12: case 13: // PIX SetMarker / BeginEvent / EndEvent
    case 14: case 15:          // PIX InsertGpuMarker / InsertTimingMarker
      d3d_note_pix_marker(rt, hrt, 1, slot, g);
      g[CPU_RAX] = 0; return;
    case 23: case 24:          // SuspendX/ResumeX
      g[CPU_RAX] = 0; return;
    case 31: { // CopyPageMappingsBatchX(this, count@RDX, batches@R8, pool@R9, poolPages@stack[4], flags@stack[5])
      uint32_t count = (uint32_t)g[CPU_RDX];
      uint64_t batches_va = g[CPU_R8];
      uint64_t pool_va = g[CPU_R9];
      uint64_t stk[2] = {0, 0};
      if (g[CPU_RSP] > UINT64_MAX - 0x28ull ||
          hostRead(hrt, g[CPU_RSP] + 0x28ull, stk, sizeof stk) != 0) {
        static _Atomic uint32_t stk_err_log = 0;
        if (atomic_fetch_add_explicit(&stk_err_log, 1u, memory_order_relaxed) < 16u) {
          rt_log("[CopyPageMappingsBatchX] stack read failed at rsp=0x%llx -> E_INVALIDARG",
                 (unsigned long long)g[CPU_RSP]);
        }
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint32_t pool_pages = (uint32_t)stk[0];
      uint32_t flags = (uint32_t)stk[1];
      XnPageMapBridgeCtx bctx = { .rt = rt, .hrt = hrt, .inner_queue = q->inner };
      GfxPageMapOps ops = {
        .ctx = &bctx,
        .read_guest = cpm_read_guest,
        .page_at = cpm_page_at,
        .submit_scatter = cpm_submit_scatter,
        .log_msg = cpm_log_msg,
      };
      uint32_t mapped = 0;
      uint64_t dst0 = 0;
      uint32_t pg0 = MEM_NONE;
      uint64_t qturn = gfxQueueOrderReserveXs(q);
      gfxQueueOrderWaitXs(q, qturn);
      int cap_h = rt_cap_v2_submit_enter(rt);
      HRESULT hr = gfxCopyPageMappingsBatch(count, batches_va, pool_va, pool_pages, flags,
                                            MEM_PAGE, MEM_NONE, &rt->page_map_counters, &ops,
                                            &mapped, &dst0, &pg0);
      rt_cap_v2_submit_leave(rt, cap_h);
      gfxQueueOrderReleaseXs(q, qturn);
      if (mapped > 0) {
        static _Atomic uint32_t cpm_log = 0;
        uint32_t ln = atomic_fetch_add(&cpm_log, 1);
        if (ln < 16 || hr != S_OK) {
          rt_log("[CopyPageMappingsBatchX #%u] q=%p batches=%u pages=%u pool=0x%llx(%u) flags=0x%x dst0=0x%llx pg0=%u hr=0x%x",
                 ln, (void *)q->inner, count, mapped, (unsigned long long)pool_va, pool_pages,
                 flags, (unsigned long long)dst0, pg0, (unsigned)hr);
        }
      }
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }
    case 16: { // Signal(this, fence, value)
      void *f = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_FENCE);
      if (!f) { g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return; }
      uint64_t qturn = gfxQueueOrderReserveXs(q);
      gfxQueueOrderWaitXs(q, qturn);
      int cap_h = rt_cap_v2_submit_enter(rt);
      HRESULT hr = q->v->Signal(q, f, g[CPU_R8]);
      rt_cap_v2_submit_leave(rt, cap_h);
      gfxQueueOrderReleaseXs(q, qturn);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr;
      return;
    }
    case 17: { // Wait(this, fence, value)
      void *f = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_FENCE);
      if (!f) { g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return; }
      uint64_t qturn = gfxQueueOrderReserveXs(q);
      gfxQueueOrderWaitXs(q, qturn);
      int cap_h = rt_cap_v2_submit_enter(rt);
      HRESULT hr = q->v->Wait(q, f, g[CPU_R8]);
      rt_cap_v2_submit_leave(rt, cap_h);
      gfxQueueOrderReleaseXs(q, qturn);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr;
      return;
    }
    case 18: { // GetTimestampFrequency(this, *freq)
      UINT64 hz = 0;
      HRESULT hr = q->v->GetTimestampFrequency(q, &hz);
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &hz, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }
    case 19: { // GetClockCalibration(this, *gpu, *cpu)
      UINT64 gt = 0, ct = 0;
      HRESULT hr = q->v->GetClockCalibration(q, &gt, &ct);
      if (g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &gt, 8);
      if (g[CPU_R8])  hostWrite(hrt, g[CPU_R8], &ct, 8);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }
    case 32: { // PresentX(this, nPlanes, *planes, *params)
      static _Thread_local int s_present_qos = 0;
      if (__builtin_expect(!s_present_qos, 0)) {
        s_present_qos = 1;
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
      }
      uint32_t np = (uint32_t)g[CPU_RDX];
      // Validate the plane pointers before changing the pacer.
      GfxPresentParamsWire pparams = {0};
      uint32_t has_pparams = 0u;
      if (g[CPU_R9]) {
        if (hostRead(hrt, g[CPU_R9], &pparams, sizeof pparams) != 0) {
          rt_log("D3D12 Queue::PresentX: unreadable pPresentParameters -> E_INVALIDARG");
          g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
        }
        has_pparams = 1u;
      }
      if (np > 0u && !g[CPU_R8]) {
        rt_log("D3D12 Queue::PresentX: nPlanes=%u with null pPlaneParameters -> E_INVALIDARG", np);
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      // Fail closed on absurd plane counts, and validate ALL np planes (never skip plane 5+).
      if (np > 64u) {
        rt_log("D3D12 Queue::PresentX: excessive nPlanes=%u (> 64) -> E_INVALIDARG", np);
        g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
      }
      uint32_t maxp_read = (g[CPU_R8] && np > 0u) ? (np > 4u ? 4u : np) : 0u;
      GfxPresentPlaneWire planes_wire[4];
      memset(planes_wire, 0, sizeof planes_wire);
      uint32_t plane_flags_or = 0u;
      uint32_t plane_color_space_or = 0u;
      uint32_t plane_scale_filter_or = 0u;
      int hdr10 = 0;   // XNATIVE_HDR: plane 0 is an HDR10 picture
      uint64_t pt_tok = 0ull;
      int distinct_plane_tokens = 0;
      {
        uint32_t src_rect_mask = 0u;
        int32_t first_rect[4] = {0, 0, 0, 0};
        int have_rect = 0;
        for (uint32_t p = 0u; p < np; p++) {
          uint64_t off = (uint64_t)p * (uint64_t)sizeof(GfxPresentPlaneWire);
          if (UINT64_MAX - g[CPU_R8] < off) {
            rt_log("D3D12 Queue::PresentX: pPlaneParameters address overflow (plane %u/%u) -> E_INVALIDARG", p, np);
            g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
          }
          GfxPresentPlaneWire pw_one;
          if (hostRead(hrt, g[CPU_R8] + off, &pw_one, sizeof pw_one) != 0) {
            rt_log("D3D12 Queue::PresentX: unreadable pPlaneParameters plane %u/%u -> E_INVALIDARG", p, np);
            g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
          }
          if (p < 4u) planes_wire[p] = pw_one;
          plane_flags_or |= pw_one.flags;
          plane_color_space_or |= pw_one.color_space;
          plane_scale_filter_or |= pw_one.scale_filter;
          if (pw_one.token != 0ull) {
            if (pt_tok == 0ull) pt_tok = pw_one.token;
            else if (pw_one.token != pt_tok) distinct_plane_tokens = 1;
          }
          if (pw_one.p_src_view_rects_va != 0ull) {
            // Validate EVERY plane's non-null pSourceRects guest pointer across all np planes.
            int32_t rect_tmp[4] = {0, 0, 0, 0};
            if (hostRead(hrt, pw_one.p_src_view_rects_va, rect_tmp, sizeof rect_tmp) != 0) {
              rt_log("D3D12 Queue::PresentX: unreadable pSourceRects on plane %u/%u -> E_INVALIDARG", p, np);
              g[CPU_RAX] = (uint64_t)(uint32_t)E_INVALIDARG; return;
            }
            src_rect_mask |= (p < 32u) ? (1u << p) : (1u << 31);
            if (!have_rect) {
              memcpy(first_rect, rect_tmp, sizeof first_rect);
              have_rect = 1;
            }
          }
        }
        // XNATIVE_HDR: the scene comes first from here on, whichever order the game used (xn_hdr.h).
        if (rt->hdr_nits > 0.0f && maxp_read) {
          uint32_t cs[4] = {0};
          for (uint32_t p = 0u; p < maxp_read; p++) cs[p] = planes_wire[p].color_space;
          const int scene = xnHdrScenePlane(cs, maxp_read);
          if (scene > 0) { const GfxPresentPlaneWire t = planes_wire[0]; planes_wire[0] = planes_wire[scene]; planes_wire[scene] = t; }
          hdr10 = scene >= 0;
          static _Atomic uint32_t said;   // each kind of present once: 1 no HDR10 plane, 2 scene first, 4 scene behind
          const uint32_t kind = scene < 0 ? 1u : scene == 0 ? 2u : 4u;
          if (!(atomic_load_explicit(&said, memory_order_relaxed) & kind) && !(atomic_fetch_or(&said, kind) & kind))
            rt_log("[HDR] PresentX f=%llu planes=%u colour spaces %u %u %u %u: %s", (unsigned long long)atomic_load_explicit(&rt->present_count, memory_order_relaxed) + 1ull,
                   np, cs[0], cs[1], cs[2], cs[3], scene < 0 ? "no HDR10 plane, shown as SDR" : scene ? "HDR10 scene behind another plane, put first" : "HDR10 scene first");
        }
        uint32_t cs0 = maxp_read ? planes_wire[0].color_space : 0u;
        uint32_t sf0 = maxp_read ? planes_wire[0].scale_filter : 0u;
        uint64_t fno_hint = atomic_load_explicit(&rt->present_count, memory_order_relaxed) + 1ull;
        if (gfxPacingRecordPresentX(&rt->pacing_table, pparams.flags, np, src_rect_mask,
                                    have_rect ? first_rect : NULL, plane_flags_or,
                                    cs0, sf0, has_pparams)) {
          rt_log("D3D12 Queue::PresentX(f=%llu planes=%u flags=0x%x srect=0x%x pflags=0x%x cs=%u sf=%u)",
                 (unsigned long long)fno_hint, np, pparams.flags, src_rect_mask, plane_flags_or, cs0, sf0);
        }
      }
      // Count unexpected plane, colour and scaling settings and log each once while still returning S_OK.
      {
        char plane_unimpl[256] = "";
        if (np == 0u) {
          gfxFramePacerNoteUnimpl(&rt->pacer, GFX_PACER_UNIMPL_PRESENT_ZERO_PLANES,
                                  "PresentX nPlanes=0 (null/black display swap) unobserved in F12a",
                                  plane_unimpl, sizeof plane_unimpl);
          if (plane_unimpl[0]) rt_log("[F12b UNIMPL] %s", plane_unimpl);
        } else if (np > 2u) {
          gfxFramePacerNoteUnimpl(&rt->pacer, GFX_PACER_UNIMPL_PRESENT_EXTRA_PLANES,
                                  "PresentX nPlanes>2 unobserved in F12a (compositing first 2 planes)",
                                  plane_unimpl, sizeof plane_unimpl);
          if (plane_unimpl[0]) rt_log("[F12b UNIMPL] %s", plane_unimpl);
        }
        if (plane_flags_or != 0u || distinct_plane_tokens) {
          plane_unimpl[0] = '\0';
          gfxFramePacerNoteUnimpl(&rt->pacer, GFX_PACER_UNIMPL_PRESENT_PLANE_MODE,
                                  "PresentX non-zero plane flags or distinct per-plane tokens unobserved in F12a",
                                  plane_unimpl, sizeof plane_unimpl);
          if (plane_unimpl[0]) rt_log("[F12b UNIMPL] %s", plane_unimpl);
        }
        if ((plane_color_space_or != 0u && !(hdr10 && plane_color_space_or == XN_HDR_CS_HDR10)) || plane_scale_filter_or != 0u) {
          plane_unimpl[0] = '\0';
          gfxFramePacerNoteUnimpl(&rt->pacer, GFX_PACER_UNIMPL_PRESENT_COLOR_SCALE,
                                  "PresentX non-default color_space or scale_filter unobserved in F12a (counted; S_OK)",
                                  plane_unimpl, sizeof plane_unimpl);
          if (plane_unimpl[0]) rt_log("[F12b UNIMPL] %s", plane_unimpl);
        }
      }

      uint32_t pflags = has_pparams ? pparams.flags : 0u;
      int has_win = atomic_load_explicit(&rt->has_window_flag, memory_order_acquire);
      static int pd_env_set = -1;
      if (pd_env_set < 0) { const char *pd = getenv("XNATIVE_DUMP_PASSES"); pd_env_set = (pd && *pd) ? 1 : 0; }
      XnThumbCtx *thumb_now = atomic_load_explicit(&rt->thumb, memory_order_acquire);
      int cap_v2_active = 0;
      if (__builtin_expect(rt->capture_v2_frame != 0ull, 0)) {
        cap_v2_active = (!atomic_load_explicit(&rt->capture_v2_done, memory_order_acquire) &&
                         !atomic_load_explicit(&rt->capture_v2_failed, memory_order_acquire)) ? 1 : 0;
      }
      uint32_t maxp = 0u;
      void *plane_res[4] = {0};
      ExecHandle plane_tex[4] = {0};
      uint32_t p0_fmt = 0u;
      int have_planes_block = (rt->dump_frames_dir != NULL || has_win || thumb_now || pd_env_set || cap_v2_active) && maxp_read > 0u;
      if (have_planes_block) {
        maxp = maxp_read;
        uint64_t pw[36] = {0};
        memcpy(pw, planes_wire, (size_t)maxp * sizeof planes_wire[0]);
        for (uint32_t p = 0; p < maxp; p++) {
          uint64_t pp = pw[p * 9 + 2]; // +0x10 ppResources
          void *xs_res = com_unwrap_proxy(rt, pp, COM_KIND_D3D_RES);
          if (!xs_res && pp >= 0x10000) {
            uint64_t res_va = 0;
            if (hostRead(hrt, pp, &res_va, 8) == 0) xs_res = com_unwrap_proxy(rt, res_va, COM_KIND_D3D_RES);
          }
          if (!xs_res) {
            for (int w = 0; w < 6 && !xs_res; w++) {
              uint64_t cand = pw[p * 9 + w];
              xs_res = com_unwrap_proxy(rt, cand, COM_KIND_D3D_RES);
              if (!xs_res && cand >= 0x10000) {
                uint64_t rva = 0;
                if (hostRead(hrt, cand, &rva, 8) == 0) xs_res = com_unwrap_proxy(rt, rva, COM_KIND_D3D_RES);
              }
            }
          }
          plane_res[p] = xs_res;
          if (xs_res && (has_win || thumb_now || cap_v2_active)) {
            uint32_t pf = 0u;
            plane_tex[p] = gfxXsResourceTex(xs_res, NULL, NULL, &pf);
            if (p == 0u) p0_fmt = pf;
          }
        }
      }

      // F12b (B1/B3/B4/B6): Wait for N=2 capacity UNLOCKED, then serialize monotonic slot/frame_no
      // reservation with execPresentPlanesEx + execSignal + execFenceNotify under present_submit_mu.
      // Never submits unpaced work once stopping/execIsDead; DO_NOT_WAIT returns WAS_STILL_DRAWING when full.
      int did_present2 = (np > 0u && have_planes_block && (has_win || thumb_now) && (plane_tex[0] || plane_tex[1])) ? 1 : 0;
      int need_handoff = (has_win && did_present2) ? 1 : 0;
      uint64_t fno = 0ull;
      uint64_t pace_seq = 0ull;
      uint64_t dpf = 0ull;
      GfxDropCounts skips = {0};   // draws left out up to this present (frames.tsv skip_*)
      ExecTripwires tw = {0};
      int tw_changed = 0;
      char tw_rinfo[384] = "";
      int submit_iter = 0;
      int cap_v2_exit_rc = -1;
      int cap_v2_we_stop = 0;
      for (;;) {
        if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
            (rt->exec && execIsDead(rt->exec))) {
          gfxFramePacerShutdown(&rt->pacer);
          g[CPU_RAX] = 0; return;
        }
        if (__builtin_expect(rt->capture_v2_frame != 0ull, 0)) {
          // Always check cap_v2_gate_busy independently of capture_v2_done /
          // capture_v2_failed so a concurrent PresentX cannot slip past a busy capture gate
          // between done/failed publication and stopping=1.
          pthread_mutex_lock(&rt->cap_v2_gate_mu);
          if ((pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) && rt->cap_v2_gate_busy) {
            pthread_mutex_unlock(&rt->cap_v2_gate_mu);
            gfxFramePacerNoteDoNotWaitDrop(&rt->pacer);
            g[CPU_RAX] = (uint64_t)GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING; return;
          }
          while (rt->cap_v2_gate_busy &&
                 !atomic_load_explicit(&rt->stopping, memory_order_acquire) &&
                 !(rt->exec && execIsDead(rt->exec))) {
            pthread_cond_wait(&rt->cap_v2_gate_cv, &rt->cap_v2_gate_mu);
          }
          pthread_mutex_unlock(&rt->cap_v2_gate_mu);
          if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
              (rt->exec && execIsDead(rt->exec))) {
            gfxFramePacerShutdown(&rt->pacer);
            g[CPU_RAX] = 0; return;
          }
          cap_v2_active = (!atomic_load_explicit(&rt->capture_v2_done, memory_order_acquire) &&
                           !atomic_load_explicit(&rt->capture_v2_failed, memory_order_acquire)) ? 1 : 0;
        }
        char p_unimpl[256] = "";
        uint32_t wflags = (submit_iter == 0) ? pflags : (pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT);
        uint32_t whr = gfxFramePacerWaitPresentCapacity(&rt->pacer, wflags, p_unimpl, sizeof p_unimpl);
        if (p_unimpl[0]) rt_log("[F12b UNIMPL] %s", p_unimpl);
        if (whr == GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING) {
          g[CPU_RAX] = (uint64_t)whr; return;
        }
        if (whr != GFX_PACER_HR_S_OK) {
          g[CPU_RAX] = 0; return;
        }
        submit_iter++;

        // Acquire per-queue FIFO order turn BEFORE present_submit_mu (strict DAG:
        // order_turn -> present_submit_mu -> cap_v2_rwlock -> q->submit_mu -> d->queue_mu ->
        // {gfxLock, tex.big}; cap_v2_gate_mu is a pure leaf mutex). A PresentX waiting on a cold
        // PSO on queue A NEVER holds present_submit_mu (so sibling queue B's PresentX & DO_NOT_WAIT
        // never stall or spuriously drop), and PresentX releases BOTH present_submit_mu and order_turn
        // BEFORE any blocking pace-fence / capture-gate wait.
        uint64_t qturn = 0ull;
        int qturn_held = 0;
        int present_mu_held = 0;
        int cap_v2_gate_owned = 0;
        if (pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) {
          if (!gfxQueueOrderTryAcquireXs(q, &qturn)) {
            gfxFramePacerNoteDoNotWaitDrop(&rt->pacer);
            g[CPU_RAX] = (uint64_t)GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING; return;
          }
          qturn_held = 1;
          if (pthread_mutex_trylock(&rt->present_submit_mu) != 0) {
            gfxQueueOrderReleaseXs(q, qturn);
            gfxFramePacerNoteDoNotWaitDrop(&rt->pacer);
            g[CPU_RAX] = (uint64_t)GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING; return;
          }
          present_mu_held = 1;
        } else {
          qturn = gfxQueueOrderReserveXs(q);
          gfxQueueOrderWaitXs(q, qturn);
          qturn_held = 1;
          pthread_mutex_lock(&rt->present_submit_mu);
          present_mu_held = 1;
        }
        #define RELEASE_PRESENT_MUTEX() do { if (present_mu_held) { pthread_mutex_unlock(&rt->present_submit_mu); present_mu_held = 0; } } while (0)
        #define RELEASE_PRESENT_QTURN() do { if (qturn_held) { gfxQueueOrderReleaseXs(q, qturn); qturn_held = 0; } } while (0)
        #define RELEASE_PRESENT_BOTH()  do { RELEASE_PRESENT_MUTEX(); RELEASE_PRESENT_QTURN(); } while (0)
        if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
            (rt->exec && execIsDead(rt->exec))) {
          RELEASE_PRESENT_BOTH();
          gfxFramePacerShutdown(&rt->pacer);
          g[CPU_RAX] = 0; return;
        }
        if (__builtin_expect(rt->capture_v2_frame != 0ull, 0)) {
          // Recheck cap_v2_gate_busy unconditionally under present_submit_mu so capture-gate
          // owners stay serialized across done/failed -> stopping=1 transition.
          pthread_mutex_lock(&rt->cap_v2_gate_mu);
          int gate_busy = rt->cap_v2_gate_busy;
          pthread_mutex_unlock(&rt->cap_v2_gate_mu);
          if (gate_busy) {
            RELEASE_PRESENT_BOTH();
            if (pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) {
              gfxFramePacerNoteDoNotWaitDrop(&rt->pacer);
              g[CPU_RAX] = (uint64_t)GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING; return;
            }
            continue;
          }
          cap_v2_active = (!atomic_load_explicit(&rt->capture_v2_done, memory_order_acquire) &&
                           !atomic_load_explicit(&rt->capture_v2_failed, memory_order_acquire)) ? 1 : 0;
        }
        has_win = atomic_load_explicit(&rt->has_window_flag, memory_order_acquire);
        thumb_now = atomic_load_explicit(&rt->thumb, memory_order_acquire);
        uint64_t fno_cand = atomic_load_explicit(&rt->present_count, memory_order_relaxed) + 1ull;
        int cap_v2_this_frame = (cap_v2_active && fno_cand == rt->capture_v2_frame) ? 1 : 0;
        int cap_v2_pregate_cand = (cap_v2_active && rt->capture_v2_frame > 1ull && fno_cand == rt->capture_v2_frame - 1ull) ? 1 : 0;
        // Preserve non-blocking DO_NOT_WAIT semantics before present_count++ or cap_v2_rwlock wrlock:
        // if DO_NOT_WAIT would trigger a synchronous capture pre-gate (N-1) or target-frame (N) wait/lock,
        // drop immediately without stalling or consuming frame N-1/N.
        if (__builtin_expect((pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) != 0u &&
                             (cap_v2_this_frame || cap_v2_pregate_cand), 0)) {
          RELEASE_PRESENT_BOTH();
          gfxFramePacerNoteDoNotWaitDrop(&rt->pacer);
          g[CPU_RAX] = (uint64_t)GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING; return;
        }
        did_present2 = (np > 0u && have_planes_block && (has_win || thumb_now || cap_v2_this_frame) && (plane_tex[0] || plane_tex[1])) ? 1 : 0;
        need_handoff = (has_win && did_present2) ? 1 : 0;
        uint32_t pace_slot = 0u;
        p_unimpl[0] = '\0';
        uint32_t thr = gfxFramePacerTryBeginPresent(&rt->pacer, pt_tok, fno_cand, pflags, need_handoff,
                                                    &pace_seq, &pace_slot, p_unimpl, sizeof p_unimpl);
        if (p_unimpl[0]) rt_log("[F12b UNIMPL] %s", p_unimpl);
        if (thr == GFX_PACER_HR_RETRY) {
          RELEASE_PRESENT_BOTH();
          continue;
        }
        if (thr == GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING) {
          RELEASE_PRESENT_BOTH();
          g[CPU_RAX] = (uint64_t)thr; return;
        }
        if (thr != GFX_PACER_HR_S_OK) {
          RELEASE_PRESENT_BOTH();
          g[CPU_RAX] = 0; return;
        }

        // Single exclusive per-frame execTripwires consumer & probe metadata prep BEFORE final teardown check.
        if (rt->exec) execTripwires(rt->exec, &tw);
        static uint64_t prev_draws = 0;
        uint64_t cur_draws = atomic_load_explicit(&rt->stat_draws, memory_order_relaxed);
        dpf = cur_draws - prev_draws;
        // Read here, still holding this queue's turn: the next frame's submits cannot have added to it yet.
        if (rt->frames_tsv_fp && rt->inner_gfx_dev) skips = gfxDropCounts(rt->inner_gfx_dev);

        static uint32_t prev_tw[4] = {0, 0, 0, 0};
        tw_changed = (tw.view_gen_mismatch != prev_tw[0] || tw.dummy_tex_sampled != prev_tw[1] ||
                      tw.view_foreign_desc != prev_tw[2] || tw.uav_write_dropped != prev_tw[3]);
        if (tw_changed) {
          static uint32_t dummy_probes = 0;
          uint32_t probe_row = 0u;
          if (tw.dummy_tex_sampled != prev_tw[1] && tw.first[1].row) probe_row = tw.first[1].row;
          else if (tw.view_foreign_desc != prev_tw[2] && tw.first[2].row) probe_row = tw.first[2].row;
          else if (tw.view_gen_mismatch != prev_tw[0] && tw.first[0].row) probe_row = tw.first[0].row;
          else if (tw.uav_write_dropped != prev_tw[3] && tw.first[3].row) probe_row = tw.first[3].row;
          if (probe_row && dummy_probes < 2000u && rt->inner_gfx_dev) {
            dummy_probes++;
            gfxProbeRow(rt->inner_gfx_dev, probe_row, tw_rinfo, sizeof tw_rinfo);
            if (tw.dummy_tex_sampled != prev_tw[1] && probe_row == tw.first[1].row) {
              ExecRowLazy lz;
              if (rt->exec && execRowLazyInfo(rt->exec, tw.first[1].row, &lz)) {
                size_t ln = strlen(tw_rinfo);
                snprintf(tw_rinfo + ln, sizeof tw_rinfo - ln, " dummy_since=%u made=%u tickets=%u->%u arrivals=%u->%u by=%p,%p ref=%p",
                         lz.dummy_f, lz.made_f, lz.dummy_t, lz.made_t, lz.dummy_arr, lz.made_arr, lz.made_by, lz.made_by2,
                         (void *)&execRowLazyInfo);
              }
            }
          }
        }
        int store_pmeta = (np > 0u) && have_planes_block && thumb_now && (plane_tex[0] || plane_tex[1]);
        uint32_t mflags = (store_pmeta && plane_tex[1]) ? GFX_THUMB_FLAG_HAS_UI : 0u;
        if (store_pmeta && gfxDxgiFormatIsHdr(p0_fmt)) mflags |= GFX_THUMB_FLAG_HDR;
        uint64_t f_ticket = (store_pmeta && rt->exec) ? execCommitted(rt->exec) : 0ull;
        // Sync the planes before the final stop check because this takes the coherence locks.
        if (have_planes_block) present_sync_planes(rt, plane_res, maxp);
        // Record tripwire/present_meta (takes tw_snap_mu) BEFORE the final stopping/execIsDead
        // check using exact fno_cand so ZERO blocking locks separate that check from present_count++
        // and execPresentPlanesEx + execSignal + execFenceNotify.
        rt_record_tripwire_and_present_meta(rt, &tw, tw_changed ? tw_rinfo : NULL,
                                            store_pmeta, fno_cand, f_ticket, dpf, mflags);

        // Final stopping / execIsDead / per-slot fence check RIGHT before incrementing
        // rt->present_count and enqueuing execPresentPlanesEx + execSignal + execFenceNotify.
        XnPaceSlotFence *pf = (pace_slot < GFX_PACER_RING_CAP) ? &rt->pace_fences[pace_slot] : NULL;
        if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
            !rt->exec || !pf || !pf->fence || execIsDead(rt->exec)) {
          gfxFramePacerCancelPresent(&rt->pacer, pace_seq);
          gfxFramePacerShutdown(&rt->pacer);
          RELEASE_PRESENT_BOTH();
          g[CPU_RAX] = 0; return;
        }

        // Accepted under present_submit_mu: commit strictly monotonic fno & enqueue in exact pace_seq order.
        fno = atomic_fetch_add_explicit(&rt->present_count, 1u, memory_order_relaxed) + 1ull;
        xnAlarmFrame(fno, xnProf3dFrame());
        prev_draws = cur_draws;
        if (tw_changed) {
          prev_tw[0] = tw.view_gen_mismatch; prev_tw[1] = tw.dummy_tex_sampled;
          prev_tw[2] = tw.view_foreign_desc; prev_tw[3] = tw.uav_write_dropped;
        }
        if (__builtin_expect(cap_v2_this_frame, 0)) {
          // Pause sibling submissions from LiveBegin through the GPU drain until Finish.
          pthread_mutex_lock(&rt->cap_v2_gate_mu);
          rt->cap_v2_gate_busy = 1;
          pthread_mutex_unlock(&rt->cap_v2_gate_mu);
          cap_v2_gate_owned = 1;
          pthread_rwlock_wrlock(&rt->cap_v2_rwlock);
          int has_sink = (has_win || thumb_now != NULL) ? 1 : 0;
          uint64_t p2_drop_before = rt->exec ? execPresent2Dropped(rt->exec) : 0ull;
          int exp_phase = CAP_V2_PHASE_GATED;
          if (!atomic_compare_exchange_strong_explicit(&rt->capture_v2_phase, &exp_phase, CAP_V2_PHASE_RECORDING,
                                                       memory_order_acq_rel, memory_order_acquire)) {
            atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
            rt_log("[CAPTURE_V2_FAIL] frame=%llu executor not in GATED phase (phase=%d)",
                   (unsigned long long)fno, exp_phase);
            if (did_present2) {
              uint32_t p2_flags = ((pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) ? EXEC_PRESENT2_DO_NOT_WAIT : 0u) | (hdr10 ? EXEC_PRESENT2_HDR10 : 0u);
              execPresentPlanesEx(rt->exec, gfxQueueIndex(q->inner), plane_tex[0], plane_tex[1], fno, p2_flags);
            }
            atomic_store_explicit(&pf->pending_seq, pace_seq, memory_order_release);
            execSignal(rt->exec, gfxQueueIndex(q->inner), pf->fence, pace_seq);
            execFenceNotifyEx(pf->fence, pace_seq, rt_on_pace_slot_gpu_done_ex, pf);
            cap_v2_exit_rc = 1;
          } else if ((pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) != 0u || !did_present2) {
            // Capture needs a blocking present with at least one usable plane.
            atomic_store_explicit(&rt->capture_v2_gated_since_ns, 0ull, memory_order_release);
            atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
            rt_log("[CAPTURE_V2_FAIL] frame=%llu rejected target frame (do_not_wait=%u did_present2=%d np=%u)",
                   (unsigned long long)fno, (pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) ? 1u : 0u, did_present2, np);
            atomic_store_explicit(&pf->pending_seq, pace_seq, memory_order_release);
            execSignal(rt->exec, gfxQueueIndex(q->inner), pf->fence, pace_seq);
            execFenceNotifyEx(pf->fence, pace_seq, rt_on_pace_slot_gpu_done_ex, pf);
            execGate(rt->exec, 0);
            atomic_store_explicit(&rt->capture_v2_phase, CAP_V2_PHASE_FAILED, memory_order_release);
            cap_v2_exit_rc = 1;
          } else {
            atomic_store_explicit(&rt->capture_v2_gated_since_ns, 0ull, memory_order_release);
            uint64_t pt0 = xnProfNowNs();
            execPresentPlanesEx(rt->exec, gfxQueueIndex(q->inner), plane_tex[0], plane_tex[1], fno, hdr10 ? EXEC_PRESENT2_HDR10 : 0u);
            xnProfAddPresent(xnProfNowNs() - pt0);

            // Rename the staging directory only when all checks pass.
            char parent_dir[PATH_MAX];
            char staging_dir[PATH_MAX];
            int stg_ok = 1;
            int pn = snprintf(parent_dir, sizeof parent_dir, "%s", rt->capture_v2_dir);
            if (pn <= 0 || (size_t)pn >= sizeof parent_dir) {
              stg_ok = 0;
            } else {
              char *sl = strrchr(parent_dir, '/');
              if (sl) {
                if (sl == parent_dir) parent_dir[1] = '\0';
                else *sl = '\0';
                if (rt_mkdir_p_checked(parent_dir) != 0) {
                  rt_log("[CAPTURE_V2_FAIL] frame=%llu mkdir parent %s failed: %s",
                         (unsigned long long)fno, parent_dir, strerror(errno));
                  stg_ok = 0;
                }
              }
            }
            int sn = snprintf(staging_dir, sizeof staging_dir, "%s.staging.%d", rt->capture_v2_dir, (int)getpid());
            if (stg_ok && (sn <= 0 || (size_t)sn >= (size_t)(PATH_MAX - 96))) {
              rt_log("[CAPTURE_V2_FAIL] frame=%llu staging path too long", (unsigned long long)fno);
              stg_ok = 0;
            }
            if (stg_ok) rt_rm_tree(staging_dir);

            const char *bid = shaderGpucBuildId();
            char bfp[64];
            snprintf(bfp, sizeof bfp, "gpuc:%.48s", (bid && *bid) ? bid : "unknown");
            char mfp[96];
            snprintf(mfp, sizeof mfp, "%s / %s",
                     (rt->mtl_dev && rt->mtl_dev.name) ? rt->mtl_dev.name.UTF8String : "Metal4",
                     [NSProcessInfo processInfo].operatingSystemVersionString.UTF8String);
            ExecCaptureConfig cap_cfg = {
              .dir = staging_dir,
              .frame_number = fno,
              .build_fingerprint = bfp,
              .machine_fingerprint = mfp,
              .max_attachment_anchors = 16u,
              .record_anchors = 1,
              .quiesce_memory = 1,
              .twins_ctx = rt->tex,             // twin placement records
              .twins = rt->tex ? texCaptureTwins : NULL,
            };
            FcapErr cap_err;
            memset(&cap_err, 0, sizeof cap_err);
            // Phase 1 while gated (captures exact guest frame + EXEC_Q_PRESENT2 without host pacer fence noise).
            ExecCaptureSession *cap_sess = stg_ok ? execCaptureLiveBegin(rt->exec, rt->mem, &cap_cfg, &cap_err) : NULL;
            // Always enqueue pacer fence signal & open gate so frame N executes on Metal 4.
            atomic_store_explicit(&pf->pending_seq, pace_seq, memory_order_release);
            execSignal(rt->exec, gfxQueueIndex(q->inner), pf->fence, pace_seq);
            execFenceNotifyEx(pf->fence, pace_seq, rt_on_pace_slot_gpu_done_ex, pf);
            execGate(rt->exec, 0);
            RELEASE_PRESENT_BOTH();
            if (!cap_sess) {
              if (stg_ok) rt_rm_tree(staging_dir);
              atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
              if (stg_ok) {
                rt_log("[CAPTURE_V2_FAIL] frame=%llu execCaptureLiveBegin failed (st=%d): %s",
                       (unsigned long long)fno, (int)cap_err.status, cap_err.what);
              }
              atomic_store_explicit(&rt->capture_v2_phase, CAP_V2_PHASE_FAILED, memory_order_release);
              cap_v2_exit_rc = 1;
            } else {
              // Wait for this frame's fence before closing the gate so an unrelated future wait cannot block it.
              int f_ok = rt_wait_pace_fence_ns(rt, pf, pace_seq, 30ull * 1000000000ull);
              int idle = 0;
              if (f_ok && !atomic_load_explicit(&rt->stopping, memory_order_acquire)) {
                execGate(rt->exec, 1);
                idle = execWaitIdleNoFault(rt->exec, 10ull * 1000000000ull);
              }
              int p2_dropped = (has_sink && rt->exec && execPresent2Dropped(rt->exec) > p2_drop_before) ? 1 : 0;
              if (!f_ok || !idle || p2_dropped ||
                  atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
                  execIsDead(rt->exec)) {
                execCaptureAbort(cap_sess);
                execGate(rt->exec, 0);
                rt_rm_tree(staging_dir);
                atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
                rt_log("[CAPTURE_V2_FAIL] frame=%llu live drain/present failed (fence=%d idle=%d p2_drop=%d stop=%d dead=%d)",
                       (unsigned long long)fno, f_ok, idle, p2_dropped,
                       atomic_load_explicit(&rt->stopping, memory_order_acquire),
                       rt->exec ? execIsDead(rt->exec) : 1);
                atomic_store_explicit(&rt->capture_v2_phase, CAP_V2_PHASE_FAILED, memory_order_release);
                cap_v2_exit_rc = 1;
              } else {
                // Phase 2 while gate is shut: execReadTexturePlane uses ahead=1 (bypasses gate) to hash anchors cleanly.
                ExecCaptureStats cap_stats;
                FcapEndRec cap_end;
                memset(&cap_stats, 0, sizeof cap_stats);
                memset(&cap_end, 0, sizeof cap_end);
                memset(&cap_err, 0, sizeof cap_err);
                FcapStatus fst = execCaptureFinish(cap_sess, 1, &cap_stats, &cap_end, &cap_err);
                execGate(rt->exec, 0);
                // Serialize stopping/failed check + atomic rename
                // + parent fsync + DONE publication under cap_v2_pub_mu so signal/stop-file/memguard
                // teardown can never exit rc=1 after rename(). Allow documented MSAA-only unchecked
                // records (unchecked == unchecked_msaa); fail closed on any non-MSAA unchecked record.
                int pub_ok = 0;
                int pub_aborted = 0;
                int pub_errno = 0;
                int unch_ok = gfxFrontCaptureUncheckedAllowed(cap_stats.unchecked, cap_stats.unchecked_msaa);
                if (fst == FCAP_OK && unch_ok) {
                  pthread_mutex_lock(&rt->cap_v2_pub_mu);
                  if (atomic_load_explicit(&rt->stopping, memory_order_acquire) ||
                      atomic_load_explicit(&rt->capture_v2_failed, memory_order_acquire)) {
                    pub_aborted = 1;
                    atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
                  } else if (rt_capture_v2_publish_staging(staging_dir, rt->capture_v2_dir) != 0) {
                    pub_errno = errno;
                    atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
                  } else {
                    pub_ok = 1;
                    atomic_store_explicit(&rt->capture_v2_done, 1, memory_order_release);
                    atomic_store_explicit(&rt->capture_v2_phase, CAP_V2_PHASE_DONE, memory_order_release);
                  }
                  pthread_mutex_unlock(&rt->cap_v2_pub_mu);
                }
                if (!pub_ok) {
                  rt_rm_tree(staging_dir);
                  atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
                  if (fst != FCAP_OK || !unch_ok || pub_aborted) {
                    rt_log("[CAPTURE_V2_FAIL] frame=%llu execCaptureFinish failed (st=%d unchecked=%u (msaa=%u) stop=%d): %s",
                           (unsigned long long)fno, (int)fst, cap_stats.unchecked, cap_stats.unchecked_msaa,
                           pub_aborted || atomic_load_explicit(&rt->stopping, memory_order_acquire), cap_err.what);
                  } else {
                    rt_log("[CAPTURE_V2_FAIL] frame=%llu atomic publish %s -> %s failed: %s",
                           (unsigned long long)fno, staging_dir, rt->capture_v2_dir, strerror(pub_errno));
                  }
                  atomic_store_explicit(&rt->capture_v2_phase, CAP_V2_PHASE_FAILED, memory_order_release);
                  cap_v2_exit_rc = 1;
                } else {
                  rt_log("[CAPTURE_V2_DONE] dir=%s frame=%llu records=%llu items=%u pages=%llu/%llu tex=%u pipes=%u anchors=%u unchecked=%u (msaa=%u) twins=%u",
                         rt->capture_v2_dir, (unsigned long long)fno,
                         (unsigned long long)cap_end.total_records,
                         cap_stats.items, (unsigned long long)cap_stats.unique_pages,
                         (unsigned long long)cap_stats.mapped_pages, cap_stats.textures,
                         cap_stats.pipelines, cap_stats.anchors, cap_stats.unchecked, cap_stats.unchecked_msaa,
                         cap_stats.twins);
                  if (rt->stop_frame == 0ull || rt->stop_frame <= fno) {
                    cap_v2_exit_rc = 0;
                  } else {
                    // Continuing past N to a later --stop-frame: release retained capture pipeline state.
                    execCaptureRetain(rt->exec, 0);
                  }
                }
              }
            }
          }
          pthread_rwlock_unlock(&rt->cap_v2_rwlock);
        } else {
          if (did_present2) {
            uint64_t pt0 = xnProfNowNs();
            uint32_t p2_flags = ((pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT) ? EXEC_PRESENT2_DO_NOT_WAIT : 0u) | (hdr10 ? EXEC_PRESENT2_HDR10 : 0u);
            execPresentPlanesEx(rt->exec, gfxQueueIndex(q->inner), plane_tex[0], plane_tex[1], fno, p2_flags);
            xnProfAddPresent(xnProfNowNs() - pt0);
          }
          // Signal dedicated per-slot fence (retired only when this exact pace_seq finishes).
          atomic_store_explicit(&pf->pending_seq, pace_seq, memory_order_release);
          execSignal(rt->exec, gfxQueueIndex(q->inner), pf->fence, pace_seq);
          execFenceNotifyEx(pf->fence, pace_seq, rt_on_pace_slot_gpu_done_ex, pf);
          int do_cap_v2_pregate = (cap_v2_active && rt->capture_v2_frame > 1ull && fno == rt->capture_v2_frame - 1ull) ? 1 : 0;
          if (__builtin_expect(do_cap_v2_pregate, 0)) {
            pthread_mutex_lock(&rt->cap_v2_gate_mu);
            rt->cap_v2_gate_busy = 1;
            pthread_mutex_unlock(&rt->cap_v2_gate_mu);
            cap_v2_gate_owned = 1;
          }
          RELEASE_PRESENT_BOTH();
          if (__builtin_expect(do_cap_v2_pregate, 0)) {
            // Wait for frame N-1's pace fence BEFORE taking cap_v2_rwlock wrlock
            // so sibling submissions needed to satisfy frame N-1's fence are never blocked by wrlock;
            // once frame N-1 finishes, take wrlock, shut execGate(1) before publishing GATED, and drain.
            int f_ok = rt_wait_pace_fence_ns(rt, pf, pace_seq, 10ull * 1000000000ull);
            int idle = 0;
            int gated_ok = 0;
            if (f_ok && !atomic_load_explicit(&rt->stopping, memory_order_acquire)) {
              pthread_rwlock_wrlock(&rt->cap_v2_rwlock);
              if (rt_capture_v2_enter_gated(rt)) {
                idle = execWaitIdleNoFault(rt->exec, 10ull * 1000000000ull);
                if (idle && !execIsDead(rt->exec) &&
                    !atomic_load_explicit(&rt->stopping, memory_order_acquire) &&
                    atomic_load_explicit(&rt->capture_v2_phase, memory_order_acquire) == CAP_V2_PHASE_GATED) {
                  gated_ok = 1;
                }
              }
              if (!gated_ok) {
                rt_capture_v2_unblock_on_abort(rt);
              }
              pthread_rwlock_unlock(&rt->cap_v2_rwlock);
            }
            if (!gated_ok) {
              rt_capture_v2_unblock_on_abort(rt);
              atomic_store_explicit(&rt->capture_v2_failed, 1, memory_order_release);
              rt_log("[CAPTURE_V2_FAIL] frame=%llu pre-gate drain failed at f=%llu (fence=%d idle=%d stop=%d dead=%d)",
                     (unsigned long long)rt->capture_v2_frame, (unsigned long long)fno,
                     f_ok, idle, atomic_load_explicit(&rt->stopping, memory_order_acquire),
                     rt->exec ? execIsDead(rt->exec) : 1);
              cap_v2_exit_rc = 1;
            } else {
              rt_log("[CAPTURE_V2] gated executor before frame #%llu (watchdog=%us)",
                     (unsigned long long)rt->capture_v2_frame, (unsigned)CAP_V2_GATE_WATCHDOG_SEC);
            }
          }
        }
        if (cap_v2_exit_rc >= 0) {
          // Preserve any prior nonzero exit_code and set stopping BEFORE waking cap_v2_gate_cv (B3).
          if (cap_v2_exit_rc != 0) rt_set_exit_code_if_zero(rt, cap_v2_exit_rc);
          cap_v2_we_stop = !atomic_exchange_explicit(&rt->stopping, 1, memory_order_acq_rel);
          gfxFramePacerShutdown(&rt->pacer);
        }
        RELEASE_PRESENT_BOTH();
        if (cap_v2_gate_owned) {
          pthread_mutex_lock(&rt->cap_v2_gate_mu);
          rt->cap_v2_gate_busy = 0;
          pthread_cond_broadcast(&rt->cap_v2_gate_cv);
          pthread_mutex_unlock(&rt->cap_v2_gate_mu);
          cap_v2_gate_owned = 0;
        }
        #undef RELEASE_PRESENT_BOTH
        #undef RELEASE_PRESENT_MUTEX
        #undef RELEASE_PRESENT_QTURN
        if (cap_v2_exit_rc > 0) {
          if (!atomic_load_explicit(&rt->has_window_flag, memory_order_acquire) && cap_v2_we_stop) {
            rt_exit_after_capture_v2_headless(rt, cap_v2_exit_rc);
          }
          g[CPU_RAX] = 0; return;
        }
        break;
      }

      if (cap_v2_exit_rc < 0) rt_tick_input(rt, fno);
      static _Atomic uint32_t active_dumps = 0;
      int want_dump = 0;
      if (cap_v2_exit_rc < 0 && rt->dump_frames_dir && g[CPU_R8] && np > 0) {
        if (__builtin_expect(g_ctl_on, 0)) {
          want_dump = dpf >= 100 && atomic_exchange(&g_ctl_dump, 0);
          uint32_t left = __atomic_load_n(&g_ctl_dump_left, __ATOMIC_RELAXED);
          if (dpf >= 100 && left) { want_dump = 1; __atomic_store_n(&g_ctl_dump_left, left - 1u, __ATOMIC_RELAXED); }
        } else if (rt->ndump_frames_at > 0) {
          const uint64_t at = rt->dump_frames_3d ? xnProf3dFrame() : fno;
          for (uint32_t di = 0; di < rt->ndump_frames_at; di++) {
            if (at >= rt->dump_frames_at[di] && at <= rt->dump_frames_to[di]) { want_dump = !rt->dump_frames_3d || dpf >= 100; break; }
          }
        } else if (fno >= 3000 && dpf >= 50) {
          static _Atomic uint32_t world_dumps = 0;
          uint32_t wd = atomic_fetch_add(&world_dumps, 1);
          // Every frame through the opening cutscene's first ~60 world frames: the visual gate's golden shots (yard, window,
          // the character's pans) are each only 2-4 frames long, and where the cutscene starts shifts by several frames run to run.
          if (wd < 60 || (wd % 5) == 0) want_dump = 1;
        } else if (atomic_load_explicit(&rt->stat_dispatches, memory_order_relaxed) > 0) {
          uint32_t ad = atomic_fetch_add(&active_dumps, 1);
          if (ad == 0 || ad == 120 || ad == 300) want_dump = 1;
        }
      }
      static uint32_t ph_disc = 0, ph_vid = 0, ph_load = 0;
      if (dpf >= 8 && !ph_vid) ph_disc++;
      if (ph_disc >= 5 && dpf == 4) {
        ph_vid++;
        if (ph_vid == 10) {
          atomic_store_explicit(&rt->probe_video_armed, 1, memory_order_release);
          want_dump = 1;
          rt_log("[PHASE] VIDEO detected at frame #%llu (dpf=%llu) — arming 1-draw probe", (unsigned long long)fno, (unsigned long long)dpf);
        }
      }
      if (ph_vid >= 10 && dpf >= 7 && dpf <= 11) {
        ph_load++;
        if (ph_load == 10) {
          atomic_store_explicit(&rt->probe_load_armed, 1, memory_order_release);
          want_dump = 1;
          rt_log("[PHASE] LOADING QUAD detected at frame #%llu (dpf=%llu) — arming 1-draw probe", (unsigned long long)fno, (unsigned long long)dpf);
        }
        if (ph_load == 14 && rt->stop_after_load && !rt->stop_frame) rt->stop_frame = fno;
      }
      xnTmGamePresent(rt->tm);
      rt_maps_hold_pump(rt, 0);   // a present: send held unmaps whose epoch is met (or out of patience)
      if (rt->exec) execPromoteDsEarlyHw2(rt->exec, 0);   // promote completed/pending ds_early HW2 at frame boundary
      if (cap_v2_exit_rc < 0) {
        if ((fno % 8u) == 0u) {
          rt_view_rows_kick(rt, fno);
        }
        if (rt->tex && (fno % 16u) == 0u && rt->mtl_dev &&
            rt->mtl_dev.currentAllocatedSize >= xnLedgerReclaimThreshold(rt->mtl_dev.recommendedMaxWorkingSetSize)) {
          (void)texReclaimRowless(rt->tex, 2u, on_tex_demat, rt);
        }
      }
      if (fno <= 5 || (fno % 250) == 0 || dpf >= 2 || want_dump) {
        ExecCounts ec = execCount(rt->exec);
        uint64_t af = atomic_load_explicit(&g_wasapi.frames_written, memory_order_relaxed);
        rt_log("=== PresentX FRAME #%llu (nPlanes=%u draws_this_frame=%llu ec:draws=%llu disp=%llu dfault=%llu conv=%llu audio_f=%llu) ===",
               (unsigned long long)fno, np, (unsigned long long)dpf,
               (unsigned long long)ec.draws, (unsigned long long)ec.dispatches,
               (unsigned long long)ec.descriptor_faults, (unsigned long long)ec.converts,
               (unsigned long long)af);
      }
      if (rt->tex && (fno == 1 || (fno % 120) == 0)) {
        static uint64_t prev_rev_jobs = UINT64_MAX;
        TexConvStats cv;
        texConvStats(rt->tex, &cv);
        if (cv.jobs[TEX_CONV_REVIVE] != prev_rev_jobs) {
          prev_rev_jobs = cv.jobs[TEX_CONV_REVIVE];
          rt_log("[REVIVE_HB f=%llu] total=%llu/%.1fMiB bridge=%llu/%llu/%.1fMiB srv=%llu/%llu/%.1fMiB "
                 "copydesc=%llu/%llu/%.1fMiB queue=%llu/%llu/%.1fMiB other=%llu/%llu/%.1fMiB",
                 (unsigned long long)fno,
                 (unsigned long long)cv.jobs[TEX_CONV_REVIVE], (double)cv.bytes[TEX_CONV_REVIVE] / 1048576.0,
                 (unsigned long long)cv.revive_calls[TEX_REVIVE_BRIDGE],
                 (unsigned long long)cv.revive_jobs[TEX_REVIVE_BRIDGE],
                 (double)cv.revive_bytes[TEX_REVIVE_BRIDGE] / 1048576.0,
                 (unsigned long long)cv.revive_calls[TEX_REVIVE_SRV],
                 (unsigned long long)cv.revive_jobs[TEX_REVIVE_SRV],
                 (double)cv.revive_bytes[TEX_REVIVE_SRV] / 1048576.0,
                 (unsigned long long)cv.revive_calls[TEX_REVIVE_COPYDESC],
                 (unsigned long long)cv.revive_jobs[TEX_REVIVE_COPYDESC],
                 (double)cv.revive_bytes[TEX_REVIVE_COPYDESC] / 1048576.0,
                 (unsigned long long)cv.revive_calls[TEX_REVIVE_QUEUE],
                 (unsigned long long)cv.revive_jobs[TEX_REVIVE_QUEUE],
                 (double)cv.revive_bytes[TEX_REVIVE_QUEUE] / 1048576.0,
                 (unsigned long long)cv.revive_calls[TEX_REVIVE_OTHER],
                 (unsigned long long)cv.revive_jobs[TEX_REVIVE_OTHER],
                 (double)cv.revive_bytes[TEX_REVIVE_OTHER] / 1048576.0);
        }
      }
      if (have_planes_block) {
        if (rt->sx_slab_mib && (fno == 1 || fno % 1000 == 0)) {
          for (uint32_t p = 0; p < maxp; ++p) {
            uint32_t w = 0, h = 0, fmt = 0;
            if (plane_res[p]) gfxXsResourceTex(plane_res[p], &w, &h, &fmt);
            rt_log("[SCALE] PresentX f=%llu nPlanes=%u t%u=%ux%u fmt=%u cs=%u",
                   (unsigned long long)fno, np, p, w, h, fmt, planes_wire[p].color_space);
          }
        }
        if (want_dump && rt->dump_frames_dir) {
          uint64_t dt0 = xnProfNowNs();
          for (uint32_t p = 0; p < maxp; p++) {
            if (plane_res[p]) dump_present_resource_png(rt, fno, p, plane_res[p], hdr10 && p == 0u);
          }
          xnProfAddPresent(xnProfNowNs() - dt0);
        }
        static const char *pd_dir = NULL;
        static int pd_checked = 0;
        if (!pd_checked) {
          pd_checked = 1;
          pd_dir = getenv("XNATIVE_DUMP_PASSES");
        }
        if (pd_dir && *pd_dir) pass_dump_live(rt, fno);
        pass_twice_live(rt);
      }
      {
        xnProfNoteFrame(fno, dpf);
        gfxShowScene(dpf);
        if (__builtin_expect(g_xn_pass_trace_on, 0)) xnPassTraceFrame(fno, xnProf3dFrame(), dpf);
        {
          XnFrameProf fp;
          xnProfSnapshotFrame(&fp);
          rt_gm_load_tick((uint32_t)MIN(fp.gpu_union_ns / 1000u, 1000000u), (uint32_t)MIN(fp.total_ns / 1000u, 1000000u), dpf);
          XnHudFrame hf = {.frame = fno, .f3d = (uint32_t)xnProf3dFrame(), .wall_us = (uint32_t)MIN(fp.total_ns / 1000u, 60000000u), .gpu_us = (uint32_t)MIN(fp.gpu_union_ns / 1000u, 60000000u),
                           .draws = (uint32_t)dpf, .tex_jobs = (uint32_t)fp.tex_conv_jobs, .tex_kb = (uint32_t)(fp.conv_up_bytes >> 10), .shader_us = (uint32_t)(fp.pso_exec_ns / 1000u),
                           .gate_us = (uint32_t)(fp.pso_gate_ns / 1000u), .gpu_wait_us = (uint32_t)(fp.gpu_wait_ns / 1000u), .readback_us = (uint32_t)(fp.readback_ns / 1000u)};
          int emit_log = dpf >= 2 || (fno % 120) == 0 || fp.total_ns >= 250000000ull;
          if (emit_log || rt->frames_tsv_fp != NULL) {
            static uint64_t prev_render_cpu_ns = 0, prev_guest_cpu_ns = 0;
            uint64_t cur_render_cpu_ns = gfxFrontCurrentThreadCpuNs();
            uint64_t cur_guest_cpu_ns = rt_snapshot_guest_cpu_ns(rt);
            uint64_t render_cpu_ns = prev_render_cpu_ns ? gfxFrontCpuDeltaNs(prev_render_cpu_ns, cur_render_cpu_ns) : 0ull;
            uint64_t guest_cpu_ns = prev_guest_cpu_ns ? gfxFrontCpuDeltaNs(prev_guest_cpu_ns, cur_guest_cpu_ns) : 0ull;
            prev_render_cpu_ns = cur_render_cpu_ns;
            prev_guest_cpu_ns = cur_guest_cpu_ns;
            ExecBreakdown eb = {0};
            if (rt->exec) execMemStats(rt->exec, &eb);
            uint64_t rss = xnProfProcessFootprintBytes();
            rt_atomic_max_u64(&rt->peak_metal_bytes, eb.mtl_allocated_bytes);
            rt_atomic_max_u64(&rt->peak_rss_bytes, rss);
            if (rt->exec && !rt_capture_v2_is_paused(rt)) {
              uint64_t q_depth = execQueuedCount(rt->exec);
              rt_atomic_max_u64(&rt->max_exec_lag,
                                gfxFrontExecLag(q_depth, eb.committed_ticket, eb.ended_ticket));
            }
            static uint64_t prev_faults = 0, prev_enc = 0, prev_bar = 0, prev_disp = 0;
            uint64_t cur_faults = rt->mem ? memCount(rt->mem).faults : 0;
            uint64_t dfaults = cur_faults >= prev_faults ? (cur_faults - prev_faults) : 0;
            prev_faults = cur_faults;
            ExecCounts ec_cur = rt->exec ? execCount(rt->exec) : (ExecCounts){0};
            uint64_t denc = ec_cur.encoders >= prev_enc ? (ec_cur.encoders - prev_enc) : 0;
            uint64_t dbar = ec_cur.barriers >= prev_bar ? (ec_cur.barriers - prev_bar) : 0;
            uint64_t ddisp = ec_cur.dispatches >= prev_disp ? (ec_cur.dispatches - prev_disp) : 0;
            hf.game_cpu_us = (uint32_t)(guest_cpu_ns / 1000u); hf.passes = (uint32_t)denc; hf.dispatches = (uint32_t)ddisp;
            hf.metal_mb = (uint32_t)(eb.mtl_allocated_bytes >> 20); hf.process_mb = (uint32_t)(rss >> 20);
            prev_enc = ec_cur.encoders; prev_bar = ec_cur.barriers; prev_disp = ec_cur.dispatches;
            int snap_has_win = 0;
            uint64_t disp_frames = 0, disp_replaced = 0, disp_cad_ns = 0;
            rt_snapshot_window_stats(rt, &snap_has_win, &disp_frames, &disp_replaced, &disp_cad_ns);

            if (rt->frames_tsv_fp != NULL) {
              GfxDropCounts dc_tsv = rt->inner_gfx_dev ? gfxDropCounts(rt->inner_gfx_dev) : (GfxDropCounts){0};
              // nb_sync_fb_n is a run total; frames.tsv gets this frame's delta.
              static uint64_t prev_nb_sync_n = 0;
              const uint64_t dnb_sync = dc_tsv.nb_sync_fb_n >= prev_nb_sync_n ? dc_tsv.nb_sync_fb_n - prev_nb_sync_n : 0;
              prev_nb_sync_n = dc_tsv.nb_sync_fb_n;
              GfxFrameTsvRow row = {
                .f = fno, .d = dpf,
                .wall_ms = (double)fp.total_ns / 1e6,
                .ugpu_ms = (double)fp.gpu_union_ns / 1e6,
                .span_ms = (double)fp.gpu_span_ns / 1e6,
                .gpu_sum_ms = (double)fp.gpu_exec_ns / 1e6,
                .gpu_cnt = fp.gpu_exec_cnt,
                .gpu_wait_ms = (double)fp.gpu_wait_ns / 1e6, .gpu_wait_cnt = fp.gpu_wait_cnt,
                .readback_ms = (double)fp.readback_ns / 1e6, .readback_cnt = fp.readback_cnt,
                .mapsync_ms = (double)fp.mapsync_ns / 1e6, .mapsync_cnt = fp.mapsync_cnt,
                .pso_ms = (double)fp.pso_ns / 1e6, .pso_cnt = fp.pso_cnt,
                .tex_conv_ms = (double)fp.tex_conv_ns / 1e6, .tex_conv_cnt = fp.tex_conv_cnt,
                .tex_conv_jobs = fp.tex_conv_jobs,
                .present_ms = (double)fp.present_ns / 1e6,
                .render_cpu_ms = (double)render_cpu_ns / 1e6,
                .guest_cpu_ms = (double)guest_cpu_ns / 1e6,
                .settle_ms = (double)fp.mem_settle_ns / 1e6, .settle_cnt = fp.mem_settle_cnt,
                .blk_ms = (double)fp.mem_blocked_ns / 1e6, .blk_cnt = fp.mem_blocked_cnt,
                .drain_cnt = fp.mem_drain_cnt, .drain_edits = fp.mem_edit_cnt,
                .enc = denc, .bar = dbar, .disp = ddisp, .flt = dfaults,
                .mtl_gb = (double)eb.mtl_allocated_bytes / (1024.0 * 1024.0 * 1024.0),
                .rss_gb = (double)rss / (1024.0 * 1024.0 * 1024.0),
                .ring_pool_mb = (double)(eb.ring_shared_pool_bytes + eb.ring_private_pool_bytes) / (1024.0 * 1024.0),
                .ring_flt_mb = (double)(eb.ring_shared_flight_bytes + eb.ring_private_flight_bytes) / (1024.0 * 1024.0),
                .has_displayed = snap_has_win ? 1 : 0,
                .displayed = disp_frames,
                .cadence_ms = (double)disp_cad_ns / 1e6,
                .drops = dc_tsv.late_draw + dc_tsv.failed_draw + dc_tsv.fmt_draw + dc_tsv.as_draw +
                         dc_tsv.rect_indexed_draw + dc_tsv.late_disp + dc_tsv.failed_disp,
                .tw_gen = tw.view_gen_mismatch, .tw_dummy = tw.dummy_tex_sampled,
                .tw_foreign = tw.view_foreign_desc, .tw_uav = tw.uav_write_dropped,
                .exec_fault = ({
                  uint64_t ef_stat = atomic_load_explicit(&rt->stat_exec_faults, memory_order_relaxed);
                  uint64_t ef_exec = rt->exec ? execFaultCounts(rt->exec).total : 0ull;
                  ef_exec > ef_stat ? ef_exec : ef_stat;
                }),
                .pso_exec_ms = (double)fp.pso_exec_ns / 1e6,
                .pso_gate_ms = (double)fp.pso_gate_ns / 1e6,
                .nb_sync_n = dnb_sync,
              };
              memcpy(row.conv_jobs, fp.conv_src_jobs, sizeof row.conv_jobs);
              memcpy(row.conv_bytes, fp.conv_src_bytes, sizeof row.conv_bytes);
              pthread_mutex_lock(&rt->frames_tsv_mu);
              if (rt->frames_tsv_fp) {
                static GfxSkipsSeen seen;
                gfxFrontFrameSkips(&seen, &skips, &row);
                gfxFrontWriteFramesTsvRow(rt->frames_tsv_fp, &row);
                if ((fno % 30u) == 0u || (rt->capture_v2_frame != 0ull && fno == rt->capture_v2_frame)) {
                  fflush(rt->frames_tsv_fp);
                  if (rt->capture_v2_frame != 0ull && fno == rt->capture_v2_frame) {
                    atomic_store_explicit(&rt->capture_v2_tsv_flushed, 1, memory_order_release);
                  }
                }
              }
              pthread_mutex_unlock(&rt->frames_tsv_mu);
            }

            if (__builtin_expect(g_xn_stall_on, 0)) {   // one line per present
              char sl[1536];
              (void)xnStallFrameLine(sl, sizeof sl);
              rt_log("[STALL_F f=%llu f3d=%llu d=%llu] wall=%.1f ugpu=%.1f guest_cpu=%.1f jobs=%llu flt=%llu | %s",
                     (unsigned long long)fno, (unsigned long long)xnProf3dFrame(), (unsigned long long)dpf,
                     (double)fp.total_ns / 1e6, (double)fp.gpu_union_ns / 1e6, (double)guest_cpu_ns / 1e6,
                     (unsigned long long)fp.conv_up_jobs, (unsigned long long)dfaults, sl);
            }
            if (emit_log) {
              char st_buf[96] = "-";
              {
                static const char *const st_names[8] = {"df_f", "df_d", "df_c", "free", "chg", "hnd", "hst", "pin"};
                size_t pos = 0;
                for (int ti = 0; ti < 8; ti++) {
                  if (fp.mem_settle_by_tag_cnt[ti]) {
                    int w = snprintf(st_buf + pos, sizeof st_buf - pos, "%s%s:%.1f(%llu)",
                                     pos ? "," : "", st_names[ti],
                                     (double)fp.mem_settle_by_tag_ns[ti] / 1e6,
                                     (unsigned long long)fp.mem_settle_by_tag_cnt[ti]);
                    if (w > 0 && pos + (size_t)w < sizeof st_buf) pos += (size_t)w;
                  }
                }
              }
              if (tw_changed) {
                rt_log("[GPU_TRIPWIRE f=%llu] gen_mis=%u(op=%u r=%u g=%u/%u) dummy=%u(op=%u r=%u g=%u w1=0x%x%s%s) foreign=%u(op=%u r=%u w0=0x%x w4=0x%x) uav_drop=%u(op=%u r=%u g=%u w1=0x%x)",
                       (unsigned long long)fno,
                       tw.view_gen_mismatch, tw.first[0].tag, tw.first[0].row, tw.first[0].aux0, tw.first[0].aux1,
                       tw.dummy_tex_sampled, tw.first[1].tag, tw.first[1].row, tw.first[1].aux0, tw.first[1].aux1,
                       tw_rinfo[0] ? " " : "", tw_rinfo,
                       tw.view_foreign_desc, tw.first[2].tag, tw.first[2].row, tw.first[2].aux0, tw.first[2].aux1,
                       tw.uav_write_dropped, tw.first[3].tag, tw.first[3].row, tw.first[3].aux0, tw.first[3].aux1);
              }
              char tw_buf[48] = "";
              if (tw.view_gen_mismatch || tw.dummy_tex_sampled || tw.view_foreign_desc || tw.uav_write_dropped) {
                snprintf(tw_buf, sizeof tw_buf, " tw=%u/%u/%u/%u",
                         tw.view_gen_mismatch, tw.dummy_tex_sampled, tw.view_foreign_desc, tw.uav_write_dropped);
              }
              char disp_buf[64] = "";
              if (snap_has_win) {
                snprintf(disp_buf, sizeof disp_buf, " displayed=%llu cadence_ms=%.2f",
                         (unsigned long long)disp_frames, (double)disp_cad_ns / 1e6);
              }
              // live-budget / depth-only draw skips since the previous [FRAME_PROF] line (only when nonzero).
              char lskip_buf[48] = "";
              {
                static uint64_t prev_lb_skip, prev_ldo_skip;
                ID3D12Device2 *lsdev = atomic_load_explicit(&rt->inner_gfx_dev, memory_order_acquire);
                if (lsdev) {
                  const GfxDropCounts lsc = gfxDropCounts(lsdev);
                  const uint64_t dlb = lsc.live_budget_skipped - prev_lb_skip, dldo = lsc.live_depthonly_skipped - prev_ldo_skip;
                  prev_lb_skip = lsc.live_budget_skipped;
                  prev_ldo_skip = lsc.live_depthonly_skipped;
                  if (dlb || dldo)
                    snprintf(lskip_buf, sizeof lskip_buf, " lskip=%llu/%llu", (unsigned long long)dlb, (unsigned long long)dldo);
                }
              }
              // the frame's readbacks split sync (full-drain) / eager (WAIT_EAGER) (only when nonzero).
              char rbk_buf[256] = "";
              {
                int k = 0;
                if (fp.rb_sync_cnt || fp.rb_eager_cnt) {
                  int w = snprintf(rbk_buf, sizeof rbk_buf, " rb_split=s%.1fms(%llu)/e%.1fms(%llu)", (double)fp.rb_sync_ns / 1e6,
                                   (unsigned long long)fp.rb_sync_cnt, (double)fp.rb_eager_ns / 1e6,
                                   (unsigned long long)fp.rb_eager_cnt);
                  if (w > 0) k = (size_t)w < sizeof rbk_buf ? w : (int)(sizeof rbk_buf - 1u);
                }
                if ((fp.mem_precise_hw0_skip || fp.mem_precise_hw0_wait) && (size_t)k + 1u < sizeof rbk_buf) {
                  int w = snprintf(rbk_buf + k, sizeof rbk_buf - (size_t)k, " phw0=%llu/%llu",
                                   (unsigned long long)fp.mem_precise_hw0_skip, (unsigned long long)fp.mem_precise_hw0_wait);
                  if (w > 0) k = (size_t)(k + w) < sizeof rbk_buf ? k + w : (int)(sizeof rbk_buf - 1u);
                }
              }
              rt_log("[FRAME_PROF f=%llu d=%llu] total=%.1fms gpu_wait=%.1fms(%llu) readback=%.1fms(%llu top=0x%llx:%.1fms/%llu/a%u) mapsync=%.1fms(%llu) pso=%.1fms(%llu) tex_conv=%.1fms(%llu/%lluj) present=%.1fms cpu=%.1fms guest_cpu_ms=%.2f | mtl=%.2fGB rss=%.2fGB ring=%.1f/%.1fMB gpu=%.1fms(%llu) ugpu=%.1fms(span=%.1f) enc=%llu bar=%llu disp=%llu settle=%.1fms(%llu %s) blk=%.1fms(%llu) drain=%llu/%llu flt=%llu%s%s conv_mib=%.2f/%.2f(%llu/%lluj)%s%s",
                     (unsigned long long)fno, (unsigned long long)dpf,
                     (double)fp.total_ns / 1e6,
                     (double)fp.gpu_wait_ns / 1e6, (unsigned long long)fp.gpu_wait_cnt,
                     (double)fp.readback_ns / 1e6, (unsigned long long)fp.readback_cnt,
                     (unsigned long long)fp.readback_top_va, (double)fp.readback_top_ns / 1e6,
                     (unsigned long long)fp.readback_top_cnt, fp.readback_top_access,
                     (double)fp.mapsync_ns / 1e6, (unsigned long long)fp.mapsync_cnt,
                     (double)fp.pso_ns / 1e6, (unsigned long long)fp.pso_cnt,
                     (double)fp.tex_conv_ns / 1e6, (unsigned long long)fp.tex_conv_cnt, (unsigned long long)fp.tex_conv_jobs,
                     (double)fp.present_ns / 1e6,
                     (double)render_cpu_ns / 1e6, (double)guest_cpu_ns / 1e6,
                     (double)eb.mtl_allocated_bytes / (1024.0 * 1024.0 * 1024.0),
                     (double)rss / (1024.0 * 1024.0 * 1024.0),
                     (double)(eb.ring_shared_pool_bytes + eb.ring_private_pool_bytes) / (1024.0 * 1024.0),
                     (double)(eb.ring_shared_flight_bytes + eb.ring_private_flight_bytes) / (1024.0 * 1024.0),
                     (double)fp.gpu_exec_ns / 1e6, (unsigned long long)fp.gpu_exec_cnt,
                     (double)fp.gpu_union_ns / 1e6, (double)fp.gpu_span_ns / 1e6,
                     (unsigned long long)denc, (unsigned long long)dbar, (unsigned long long)ddisp,
                     (double)fp.mem_settle_ns / 1e6, (unsigned long long)fp.mem_settle_cnt, st_buf,
                     (double)fp.mem_blocked_ns / 1e6, (unsigned long long)fp.mem_blocked_cnt,
                     (unsigned long long)fp.mem_drain_cnt, (unsigned long long)fp.mem_edit_cnt,
                     (unsigned long long)dfaults, disp_buf, tw_buf,
                     (double)fp.conv_up_bytes / 1048576.0, (double)fp.conv_back_bytes / 1048576.0,
                     (unsigned long long)fp.conv_up_jobs, (unsigned long long)fp.conv_back_jobs, lskip_buf, rbk_buf);
            }
          }
          rt_hud_push(&hf);
        }
      }
      if (__builtin_expect(cap_v2_exit_rc == 0, 0)) {
        if (!atomic_load_explicit(&rt->has_window_flag, memory_order_acquire) && cap_v2_we_stop) {
          rt_exit_after_capture_v2_headless(rt, 0);
        }
        g[CPU_RAX] = 0; return;
      }
      // The heartbeat can reclaim an unclaimed request on timeout. Only
      // the winner of the exchange runs teardown, after releasing submit
      // locks and recording this frame, before admitting another present.
      if (atomic_load_explicit(&rt->stop_file_pending, memory_order_relaxed) &&
          atomic_exchange(&rt->stop_file_pending, 0)) {
        rt_log("Stop file: draining at PresentX frame %llu", (unsigned long long)fno);
        rt_stop_file_exit(rt);
      }
      if (rt->stop_frame && fno >= rt->stop_frame) {
        if (!atomic_exchange(&rt->stopping, 1)) {
          // If a later frame's --stop-frame arrives concurrently right after frame N unlocked
          // present_submit_mu, wait for frame N's frames_tsv row write & flush before exiting.
          if (rt->capture_v2_frame > 0ull && fno > rt->capture_v2_frame &&
              rt->frames_tsv_fp != NULL &&
              atomic_load_explicit(&rt->capture_v2_done, memory_order_acquire)) {
            uint64_t tsv_dl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 5000000000ull;
            while (!atomic_load_explicit(&rt->capture_v2_tsv_flushed, memory_order_acquire) &&
                   clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < tsv_dl) {
              usleep(1000);
            }
          }
          GfxDropCounts dc = rt->inner_gfx_dev ? gfxDropCounts(rt->inner_gfx_dev) : (GfxDropCounts){0};
          ExecCounts ec = execCount(rt->exec);
          rt_log("[STOP_FRAME f=%llu] ec:draws=%llu disp=%llu dfault=%llu conv=%llu drops(ld=%llu,fd=%llu,fm=%llu,as=%llu,ri=%llu,lc=%llu,fc=%llu) honly=%llu ovcopy=%llu cpm(n=%llu,nh=%llu,2mb=%llu,unk=%llu,skip=%llu) — flushing cache & exiting",
                 (unsigned long long)fno, (unsigned long long)ec.draws, (unsigned long long)ec.dispatches,
                 (unsigned long long)ec.descriptor_faults, (unsigned long long)ec.converts,
                 (unsigned long long)dc.late_draw, (unsigned long long)dc.failed_draw,
                 (unsigned long long)dc.fmt_draw, (unsigned long long)dc.as_draw,
                 (unsigned long long)dc.rect_indexed_draw,
                 (unsigned long long)dc.late_disp, (unsigned long long)dc.failed_disp,
                 (unsigned long long)atomic_load_explicit(&rt->stat_host_only_commits, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&rt->stat_copy_desc_oversize, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&rt->page_map_counters.calls, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&rt->page_map_counters.no_hazard, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&rt->page_map_counters.refused_2mb, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&rt->page_map_counters.unknown_flags, memory_order_relaxed),
                 (unsigned long long)atomic_load_explicit(&rt->page_map_counters.skip_ranges, memory_order_relaxed));
          (void)rt_pso_refusal_flush_drain(rt, 2000u, 0);
          rt_drain_and_detach_present(rt);
          rt_flush_front_counters(rt, "stop-frame", 1);
          rt_destroy_thumb(rt);
          g_wasapi.started = 0;
          wasapi_out_stop();
          if (rt->exec) execCacheFlush(rt->exec);
          int cap_incomp = rt_capture_v2_fence_publish_on_teardown(rt, "stop-frame reached");
          int sf_rc = atomic_load_explicit(&rt->exit_code, memory_order_acquire);
          if (!sf_rc && cap_incomp) sf_rc = 1;
          rt_exit_drain("stop frame", XN_EXIT_DRAIN_MS);
          rt_log_mem_breakdown(rt, "stop-frame");   // the exit X-ray (after the drain: a wedged ra.coh cannot skip it)
          _exit(sf_rc);
        }
      }
      if (dpf <= 1 && !want_dump && !has_win && !rt->no_pace && !(pflags & GFX_PRESENT_FLAG_DO_NOT_WAIT)) usleep(16000);
      g[CPU_RAX] = 0; return;
    }
    default:
      d3d_log_unimpl(rt, ctx, "ID3D12CommandQueue_XS", slot);
      g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
  }
}

// a read -> read record (d3d_ebar_cls: EXEC_BARRIER_RAR) adds no
// stage edge (d3d_accum_ebarrier skipped): it orders no RAW / WAW / WAR on its resource, as the legacy path's
// read -> read drop. Its scope inclusion and UAV / discard side effects stay. ebar_rar_skipped: records skipped;
// ebar_rar_seen: RAR records.
static _Atomic uint64_t g_ebar_calls, g_ebar_fallback, g_ebar_merged_emits, g_ebar_rar_skipped, g_ebar_rar_seen;
static void d3d_ebar_g1_log(const char *tag) {
  rt_log("[EBAR_G1] %s: calls=%llu fallback=%llu merged_emits=%llu "
         "rar=1 ebar_rar_seen=%llu ebar_rar_skipped=%llu", tag ? tag : "exit",
         (unsigned long long)atomic_load_explicit(&g_ebar_calls, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&g_ebar_fallback, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&g_ebar_merged_emits, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&g_ebar_rar_seen, memory_order_relaxed),
         (unsigned long long)atomic_load_explicit(&g_ebar_rar_skipped, memory_order_relaxed));
}

static inline void d3d_accum_ebarrier(XnRuntime *rt, uint64_t list_va,
                                      uint32_t sb, uint32_t sa,
                                      uint32_t *r_after, uint32_t *r_before,
                                      uint32_t *w_after, uint32_t *w_before) {
  if (sb == D3D12_BARRIER_SYNC_NONE || sa == D3D12_BARRIER_SYNC_NONE) return;
  if (__builtin_expect(sa == D3D12_BARRIER_SYNC_SPLIT, 0)) {
    gfxSplitBarrierBegin(&rt->split_tracker, &rt->console_state, list_va, 1);
    return; // begin split: wait happens at end split
  }
  if (__builtin_expect((sb & D3D12_BARRIER_SYNC_SPLIT) != 0u, 0)) {
    gfxSplitBarrierEnd(&rt->split_tracker, &rt->console_state, list_va, 1);
  }
  uint32_t a = (sb & D3D12_BARRIER_SYNC_SPLIT) ? EXEC_STAGE_ALL : gfxBarrierSyncToStages(sb);
  uint32_t b = gfxBarrierSyncToStages(sa);
  if (!a || !b) return;
  if (b & (EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL)) {
    *r_after |= a;
    *r_before |= b & (EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL);
  }
  if (b & (EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY)) {
    *w_after |= a;
    *w_before |= b & (EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY);
  }
}

static inline void d3d_read_stack_u64s(HostRt *hrt, uint64_t rsp, uint32_t first_arg, uint64_t *out, uint32_t count) {
  memset(out, 0, (size_t)count * 8u);
  hostRead(hrt, rsp + 0x28ull + (uint64_t)(first_arg - 4u) * 8ull, out, (uint64_t)count * 8ull);
}

static __attribute__((noinline)) void d3d_list_draw_probe(XnRuntime *rt, GfxXsCommandList *cl) {
  atomic_thread_fence(memory_order_acquire);
  uint32_t cur_fno = (uint32_t)atomic_load_explicit(&rt->present_count, memory_order_relaxed);
  if (atomic_load_explicit(&rt->probe_video_armed, memory_order_acquire)) {
    uint32_t pn = atomic_fetch_add_explicit(&rt->probe_1draw_video_n, 1, memory_order_relaxed);
    if (pn < 6) {
      char tag[32]; snprintf(tag, sizeof tag, "VID_f%u_d%u", cur_fno, pn);
      gfxXsListProbeSrvs(cl, tag);
    } else {
      atomic_store_explicit(&rt->probe_video_armed, 0, memory_order_release);
    }
  } else if (atomic_load_explicit(&rt->probe_load_armed, memory_order_acquire)) {
    uint32_t pn = atomic_fetch_add_explicit(&rt->probe_1draw_load_n, 1, memory_order_relaxed);
    if (pn < 10) {
      char tag[32]; snprintf(tag, sizeof tag, "LOAD_f%u_d%u", cur_fno, pn);
      gfxXsListProbeSrvs(cl, tag);
    } else {
      atomic_store_explicit(&rt->probe_load_armed, 0, memory_order_release);
    }
  }
}

static __attribute__((noinline)) void d3d_list_resource_barrier(XnRuntime *rt, GfxXsCommandList *cl, uint64_t obj_va, uint64_t *g) {
  uint32_t total = (uint32_t)g[CPU_RDX];
  if (!total || !g[CPU_R8]) return;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  D3D12_RESOURCE_BARRIER bs[64];
  uint64_t prev_gva = 0;
  ID3D12Resource *prev_res = NULL;
  for (uint32_t off = 0; off < total; ) {
    uint32_t chunk = total - off;
    if (chunk > 64u) chunk = 64u;
    if (hostRead(hrt, g[CPU_R8] + (uint64_t)off * sizeof(D3D12_RESOURCE_BARRIER),
                 bs, chunk * sizeof(D3D12_RESOURCE_BARRIER)) != 0) break;
    for (uint32_t i = 0; i < chunk; i++) {
      if (__builtin_expect(bs[i].Flags != 0u, 0)) {
        if (bs[i].Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
          gfxSplitBarrierBegin(&rt->split_tracker, &rt->console_state, obj_va, 0);
        } else if (bs[i].Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) {
          gfxSplitBarrierEnd(&rt->split_tracker, &rt->console_state, obj_va, 0);
        }
      }
      if (bs[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && bs[i].Transition.pResource) {
        uint64_t gva = (uint64_t)(uintptr_t)bs[i].Transition.pResource;
        if (gva != prev_gva) {
          prev_gva = gva;
          prev_res = (ID3D12Resource *)com_unwrap_proxy(rt, gva, COM_KIND_D3D_RES);
        }
        bs[i].Transition.pResource = prev_res;
      } else if (bs[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && bs[i].UAV.pResource) {
        uint64_t gva = (uint64_t)(uintptr_t)bs[i].UAV.pResource;
        if (gva != prev_gva) {
          prev_gva = gva;
          prev_res = (ID3D12Resource *)com_unwrap_proxy(rt, gva, COM_KIND_D3D_RES);
        }
        bs[i].UAV.pResource = prev_res;
      } else if (bs[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        if (bs[i].Aliasing.pResourceBefore) {
          uint64_t gva = (uint64_t)(uintptr_t)bs[i].Aliasing.pResourceBefore;
          if (gva != prev_gva) {
            prev_gva = gva;
            prev_res = (ID3D12Resource *)com_unwrap_proxy(rt, gva, COM_KIND_D3D_RES);
          }
          bs[i].Aliasing.pResourceBefore = prev_res;
        }
        if (bs[i].Aliasing.pResourceAfter) {
          uint64_t gva = (uint64_t)(uintptr_t)bs[i].Aliasing.pResourceAfter;
          if (gva != prev_gva) {
            prev_gva = gva;
            prev_res = (ID3D12Resource *)com_unwrap_proxy(rt, gva, COM_KIND_D3D_RES);
          }
          bs[i].Aliasing.pResourceAfter = prev_res;
        }
      }
    }
    cl->v->ResourceBarrier(cl, chunk, bs);
    off += chunk;
  }
}

static inline int d3d_barrier_war(uint32_t before, uint32_t after) {
  const uint32_t reads = D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER |
      D3D12_BARRIER_ACCESS_INDEX_BUFFER | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE |
      D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT | D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
  const uint32_t writes = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
      D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_STREAM_OUTPUT |
      D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_RESOLVE_DEST;
  return before && !(before & ~reads) && (after & writes);
}
// one enhanced record's EXEC_BARRIER_{RAR,AFTER_WRITES,COPY_ONLY} classes. Reads are the same whitelist as
// d3d_barrier_war: COMMON (0), NO_ACCESS (0x80000000), acceleration-structure / shading-rate / video and any unknown
// bit are not reads. tex_ok: a texture record's layout / flag conditions (LayoutBefore != UNDEFINED, no DISCARD, not a
// UAV transition); 1 for buffer / global records. A split record (begin / end) is never RAR: d3d_accum_ebarrier
// drives the split tracker, so it must always run.
static inline uint32_t d3d_ebar_cls(uint32_t sync_before, uint32_t sync_after, uint32_t acc_before, uint32_t acc_after,
                                    int tex_ok) {
  const uint32_t reads = D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER |
      D3D12_BARRIER_ACCESS_INDEX_BUFFER | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE |
      D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT | D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
  const int rb = acc_before && !(acc_before & ~reads), ra = acc_after && !(acc_after & ~reads);
  uint32_t c = 0;
  if (rb && ra && tex_ok && !((sync_before | sync_after) & D3D12_BARRIER_SYNC_SPLIT)) c |= EXEC_BARRIER_RAR;
  if (!ra || !tex_ok) c |= EXEC_BARRIER_AFTER_WRITES;   // conservative: anything but a plain read may write
  if (sync_before == D3D12_BARRIER_SYNC_COPY) c |= EXEC_BARRIER_COPY_ONLY;
  return c;
}
static __attribute__((noinline)) void d3d_list_enhanced_barrier(XnRuntime *rt, GfxXsCommandList *cl, uint64_t obj_va, uint64_t *g) {
  uint32_t ng = (uint32_t)g[CPU_RDX];
  uint64_t gva = g[CPU_R8];
  if (!ng || !gva) return;
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint32_t r_after = 0, r_before = 0, w_after = 0, w_before = 0;
  gfxListBarrierCall(cl->inner);
  ExecBarrier scope = {0};
  GfxBarrierRanges scope_ranges = {0};
  const int snap_on = atomic_load_explicit(&g_exec_snap_marks, memory_order_relaxed) != 0;   // exec.h: EXEC_LIST_SNAP
  uint32_t snap[64], nsnap = 0;
  int fallback_full = ng > 64u ? 1 : 0;
  uint32_t ng_scan = ng > 64u ? 64u : ng;
  uint64_t prev_gva = 0;
  void *prev_xs = NULL;
  D3D12_BARRIER_GROUP grps[16];
  for (uint32_t goff = 0; goff < ng_scan; ) {
    uint32_t gchunk = ng_scan - goff;
    if (gchunk > 16u) gchunk = 16u;
    if (hostRead(hrt, gva + (uint64_t)goff * sizeof(D3D12_BARRIER_GROUP),
                 grps, gchunk * sizeof(D3D12_BARRIER_GROUP)) != 0) { fallback_full = 1; break; }
    for (uint32_t gi = 0; gi < gchunk; gi++) {
      uint32_t nb = grps[gi].NumBarriers;
      uint64_t bva = (uint64_t)(uintptr_t)grps[gi].pGlobalBarriers;
      if (!nb) continue;
      if (grps[gi].Type > 2u || nb > 4096u || !bva) { fallback_full = 1; break; }
      if (grps[gi].Type == D3D12_BARRIER_TYPE_GLOBAL) {
        D3D12_GLOBAL_BARRIER gb[64];
        uint32_t gcls = EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY;   // the group's classes (one NULL include)
        for (uint32_t off = 0; off < nb; ) {
          uint32_t n = nb - off; if (n > 64u) n = 64u;
          if (hostRead(hrt, bva + (uint64_t)off * sizeof gb[0], gb, n * sizeof gb[0]) != 0) { fallback_full = 1; break; }
          for (uint32_t i = 0; i < n; i++) {
            if (gb[i].SyncBefore && gb[i].SyncAfter) {
              const uint32_t c = d3d_ebar_cls(gb[i].SyncBefore, gb[i].SyncAfter, gb[i].AccessBefore, gb[i].AccessAfter, 1);
              gcls = (gcls & c) | ((gcls | c) & EXEC_BARRIER_AFTER_WRITES);
              if (c & EXEC_BARRIER_RAR) {
                atomic_fetch_add_explicit(&g_ebar_rar_seen, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&g_ebar_rar_skipped, 1, memory_order_relaxed);
                gfxListReadersChange(cl->inner, NULL, gfxBarrierSyncToStages(gb[i].SyncBefore), gfxBarrierSyncToStages(gb[i].SyncAfter));
                continue;
              }
            }
            d3d_accum_ebarrier(rt, obj_va, gb[i].SyncBefore, gb[i].SyncAfter, &r_after, &r_before, &w_after, &w_before);
          }
          off += n;
        }
        gfxBarrierIncludeRanges(&scope, &scope_ranges, NULL, 0, gcls);
      } else if (grps[gi].Type == D3D12_BARRIER_TYPE_TEXTURE) {
        D3D12_TEXTURE_BARRIER tb[32];
        for (uint32_t off = 0; off < nb; ) {
          uint32_t n = nb - off; if (n > 32u) n = 32u;
          if (hostRead(hrt, bva + (uint64_t)off * sizeof tb[0], tb, n * sizeof tb[0]) != 0) { fallback_full = 1; break; }
          for (uint32_t i = 0; i < n; i++) {
            int skip_accum = 0;
            if (!fallback_full) {
              int need_uav = gfxBarrierToUav(&tb[i]);
              int need_discard = ((tb[i].Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) &&
                                  tb[i].LayoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED &&
                                  tb[i].LayoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                                  tb[i].Subresources.NumMipLevels == 0u &&
                                  tb[i].Subresources.IndexOrFirstMipLevel == D3D12_REQ_SUBRESOURCE_ALL);
              int orders = tb[i].SyncBefore && tb[i].SyncAfter;
              // the record's classes (RAR needs a defined layout before, no DISCARD, no UAV transition).
              const int tex_ok = tb[i].LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                                 tb[i].LayoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                                 !(tb[i].Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) && !need_uav;
              const uint32_t tcls = d3d_ebar_cls(tb[i].SyncBefore, tb[i].SyncAfter, tb[i].AccessBefore, tb[i].AccessAfter, tex_ok);
              if (orders && (tcls & EXEC_BARRIER_RAR)) {
                atomic_fetch_add_explicit(&g_ebar_rar_seen, 1, memory_order_relaxed);
                skip_accum = 1; atomic_fetch_add_explicit(&g_ebar_rar_skipped, 1, memory_order_relaxed);
                void *xs = tb[i].pResource ? com_unwrap_proxy(rt, (uint64_t)(uintptr_t)tb[i].pResource, COM_KIND_D3D_RES) : NULL;
                gfxListReadersChange(cl->inner, xs ? gfxXsUnwrap(xs, GFX_XS_KIND_RESOURCE) : NULL, gfxBarrierSyncToStages(tb[i].SyncBefore), gfxBarrierSyncToStages(tb[i].SyncAfter));
              }
              if (!tb[i].pResource) {
                gfxBarrierIncludeRanges(&scope, &scope_ranges, NULL, 0, tcls);
              } else if (orders || need_uav || need_discard) {
                uint64_t rgva = (uint64_t)(uintptr_t)tb[i].pResource;
                if (rgva != prev_gva) {
                  prev_gva = rgva;
                  prev_xs = com_unwrap_proxy(rt, rgva, COM_KIND_D3D_RES);
                }
                void *inner_res = prev_xs ? gfxXsUnwrap(prev_xs, GFX_XS_KIND_RESOURCE) : NULL;
                if (inner_res && tb[i].LayoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED && tb[i].LayoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED) {
                  gfxNoteUndefined(inner_res, (tb[i].Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) != 0);
                  gfxListTakesMemory(cl->inner, inner_res);
                }
                if (orders) {
                  gfxBarrierIncludeRanges(&scope, &scope_ranges, inner_res, d3d_barrier_war(tb[i].AccessBefore, tb[i].AccessAfter), tcls);
                  // LAYOUT_UNDEFINED is the enhanced-barrier aliasing / activation idiom.
                  if (tb[i].LayoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED) scope.after |= EXEC_BARRIER_EXPLICIT_ALIAS;
                }
                if (need_uav && inner_res) gfxListMarkWritten(cl->inner, inner_res, tb[i].Subresources.IndexOrFirstMipLevel, tb[i].Subresources.NumMipLevels,
                                                                  tb[i].Subresources.FirstArraySlice, tb[i].Subresources.NumArraySlices);
                else if (inner_res && orders && tb[i].LayoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED)
                  gfxListMarkNotUav(cl->inner, inner_res, tb[i].Subresources.IndexOrFirstMipLevel, tb[i].Subresources.NumMipLevels, tb[i].Subresources.FirstArraySlice,
                                    tb[i].Subresources.NumArraySlices, !(tb[i].AccessAfter & D3D12_BARRIER_ACCESS_NO_ACCESS) && tb[i].AccessAfter == D3D12_BARRIER_ACCESS_COMMON);
                if (__builtin_expect(snap_on, 0) && prev_xs && nsnap < 64u && (tb[i].AccessBefore & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS)) {
                  const uint32_t h = gfxXsResourceTex(prev_xs, NULL, NULL, NULL);
                  if (h && (!nsnap || snap[nsnap - 1] != h)) snap[nsnap++] = h;
                }
                const uint32_t reads = tb[i].AccessAfter & (D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE);
                if (inner_res && tb[i].LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED && (reads || tb[i].AccessAfter == D3D12_BARRIER_ACCESS_COMMON))
                  gfxListMarkRead(cl->inner);
                if (need_discard && prev_xs) cl->v->DiscardResource(cl, prev_xs, NULL);
              }
            }
            if (!skip_accum) d3d_accum_ebarrier(rt, obj_va, tb[i].SyncBefore, tb[i].SyncAfter, &r_after, &r_before, &w_after, &w_before);
          }
          off += n;
        }
      } else {
        D3D12_BUFFER_BARRIER bb[32];
        for (uint32_t off = 0; off < nb; ) {
          uint32_t n = nb - off; if (n > 32u) n = 32u;
          if (hostRead(hrt, bva + (uint64_t)off * sizeof bb[0], bb, n * sizeof bb[0]) != 0) { fallback_full = 1; break; }
          for (uint32_t i = 0; i < n; i++) {
            int skip_accum = 0;
            if (!fallback_full && bb[i].SyncBefore && bb[i].SyncAfter) {
              uint64_t rgva = (uint64_t)(uintptr_t)bb[i].pResource;
              if (rgva != prev_gva) {
                prev_gva = rgva;
                prev_xs = rgva ? com_unwrap_proxy(rt, rgva, COM_KIND_D3D_RES) : NULL;
              }
              const uint32_t bcls = d3d_ebar_cls(bb[i].SyncBefore, bb[i].SyncAfter, bb[i].AccessBefore, bb[i].AccessAfter, 1);
              if (bcls & EXEC_BARRIER_RAR) {
                atomic_fetch_add_explicit(&g_ebar_rar_seen, 1, memory_order_relaxed);
                skip_accum = 1; atomic_fetch_add_explicit(&g_ebar_rar_skipped, 1, memory_order_relaxed);
                gfxListReadersChange(cl->inner, prev_xs ? gfxXsUnwrap(prev_xs, GFX_XS_KIND_RESOURCE) : NULL, gfxBarrierSyncToStages(bb[i].SyncBefore), gfxBarrierSyncToStages(bb[i].SyncAfter));
              }
              gfxBarrierIncludeRanges(&scope, &scope_ranges, prev_xs ? gfxXsUnwrap(prev_xs, GFX_XS_KIND_RESOURCE) : NULL,
                                      d3d_barrier_war(bb[i].AccessBefore, bb[i].AccessAfter), bcls);
            }
            if (!skip_accum) d3d_accum_ebarrier(rt, obj_va, bb[i].SyncBefore, bb[i].SyncAfter, &r_after, &r_before, &w_after, &w_before);
          }
          off += n;
        }
      }
    }
    goff += gchunk;
  }
  atomic_fetch_add_explicit(&g_ebar_calls, 1, memory_order_relaxed);
  if (fallback_full) {
    atomic_fetch_add_explicit(&g_ebar_fallback, 1, memory_order_relaxed);
  } else {
    const uint32_t merged_n = (r_after && w_after && r_after == w_after) ? 1u : (uint32_t)(!!r_after + !!w_after);
    if (merged_n) atomic_fetch_add_explicit(&g_ebar_merged_emits, merged_n, memory_order_relaxed);
  }
  if (fallback_full) {
    // contents unknown (unread or > 64 groups): may hold an aliasing edge.
    gfxListScopedBarrier(cl->inner, EXEC_STAGE_ALL, EXEC_STAGE_ALL,
                         (ExecBarrier){.after = EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_AFTER_WRITES});
  } else if (r_after && w_after && r_after == w_after) {
    gfxListScopedBarrierRanges(cl->inner, r_after, r_before | w_before, scope, &scope_ranges);
  } else {
    if (r_after) gfxListScopedBarrierRanges(cl->inner, r_after, r_before, scope, &scope_ranges);
    if (w_after) gfxListScopedBarrierRanges(cl->inner, w_after, w_before, scope, &scope_ranges);
  }
  for (uint32_t i = 0; i < nsnap; i++) gfxListSnapMark(cl->inner, snap[i]);
}

static __attribute__((noinline)) void d3d_list_copy_tex_region(XnRuntime *rt, GfxXsCommandList *cl, uint64_t *g, uint32_t slot) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
  D3D12_BOX box = {0};
  if (g[CPU_RDX]) hostRead(hrt, g[CPU_RDX], &dst, sizeof dst);
  uint64_t stk[4] = {0, 0, 0, 0};
  d3d_read_stack_u64s(hrt, g[CPU_RSP], 4, stk, slot == 85u ? 4u : 3u);
  if (slot == 85u) {
    gfxConsoleNoteCopyCmdFlags(&rt->console_state, (uint32_t)stk[3]);
  }
  uint64_t src_va = stk[1], box_va = stk[2];
  if (src_va) hostRead(hrt, src_va, &src, sizeof src);
  if (box_va) hostRead(hrt, box_va, &box, sizeof box);
  dst.pResource = (ID3D12Resource *)com_unwrap_proxy(rt, (uint64_t)(uintptr_t)dst.pResource, COM_KIND_D3D_RES);
  src.pResource = (ID3D12Resource *)com_unwrap_proxy(rt, (uint64_t)(uintptr_t)src.pResource, COM_KIND_D3D_RES);
  static _Atomic uint32_t ctr_log = 0;
  if (__builtin_expect(atomic_load_explicit(&ctr_log, memory_order_relaxed) < 12, 0)) {
    if (atomic_fetch_add_explicit(&ctr_log, 1, memory_order_relaxed) < 12) {
      rt_log("CopyTextureRegion(slot=%u dst=%p(t=%u sub=%u) xy=(%u,%u) src=%p(t=%u off=%llu %ux%u fmt=%u pitch=%u) box=%d)",
             slot, dst.pResource, dst.Type, dst.SubresourceIndex, (unsigned)g[CPU_R8], (unsigned)g[CPU_R9],
             src.pResource, src.Type, (unsigned long long)src.PlacedFootprint.Offset,
             src.PlacedFootprint.Footprint.Width, src.PlacedFootprint.Footprint.Height,
             src.PlacedFootprint.Footprint.Format, src.PlacedFootprint.Footprint.RowPitch, box_va != 0);
    }
  }
  xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
  if (!dst.pResource || !src.pResource) xnAlarmBad(XN_ALARM_CALL_SKIPPED, "CopyTextureRegion", 1, "unknown %s", dst.pResource ? "source" : "target");
  if (dst.pResource && src.pResource)
    cl->v->CopyTextureRegion(cl, &dst, (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9], (uint32_t)stk[0], &src, box_va ? &box : NULL);
}

static __attribute__((noinline)) void d3d_list_clears(XnRuntime *rt, cpu_ctx *ctx, GfxXsCommandList *cl, uint64_t *g, uint32_t slot) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (slot == 51) {
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {g[CPU_RDX]};
    float depth = d3d_arg_f32(ctx, 3);
    uint64_t stk[3];
    d3d_read_stack_u64s(hrt, g[CPU_RSP], 4, stk, 3);
    uint8_t stencil = (uint8_t)stk[0];
    uint32_t nr = xnAlarmLimit("clear rectangles, depth", (uint32_t)stk[1], 16);
    uint64_t rva = stk[2];
    D3D12_RECT rs[16];
    if (nr && rva) hostRead(hrt, rva, rs, nr * sizeof(D3D12_RECT));
    cl->v->ClearDepthStencilView(cl, dsv, (uint32_t)g[CPU_R8], depth, stencil, nr, (nr && rva) ? rs : NULL);
  } else if (slot == 52) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = {g[CPU_RDX]};
    FLOAT col[4] = {0};
    if (g[CPU_R8]) hostRead(hrt, g[CPU_R8], col, 16);
    uint32_t raw_nr = (uint32_t)g[CPU_R9];
    gfxConsoleNoteClearRtvNumRects(&rt->console_state, raw_nr);
    uint32_t nr = xnAlarmLimit("clear rectangles, colour", raw_nr, 16);
    uint64_t rva = nr ? d3d_read_stack_u64(rt, g[CPU_RSP], 4) : 0;
    D3D12_RECT rs[16];
    if (nr && rva) hostRead(hrt, rva, rs, nr * sizeof(D3D12_RECT));
    cl->v->ClearRenderTargetView(cl, rtv, col, nr, (nr && rva) ? rs : NULL);
  } else {
    D3D12_GPU_DESCRIPTOR_HANDLE gh = {g[CPU_RDX]};
    D3D12_CPU_DESCRIPTOR_HANDLE ch = {g[CPU_R8]};
    void *res = com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_D3D_RES);
    xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
    if (!res) { xnAlarmBad(XN_ALARM_CALL_SKIPPED, "ClearUnorderedAccessView", 1, "unknown resource 0x%llx", (unsigned long long)g[CPU_R9]); return; }
    uint64_t stk[3];
    d3d_read_stack_u64s(hrt, g[CPU_RSP], 4, stk, 3);
    uint64_t vva = stk[0], rva = stk[2];
    uint32_t nr = xnAlarmLimit("clear rectangles, writable texture", (uint32_t)stk[1], 16);
    D3D12_RECT rs[16];
    if (nr && rva) hostRead(hrt, rva, rs, nr * sizeof(D3D12_RECT));
    if (slot == 53) {
      UINT vals[4] = {0};
      if (vva) hostRead(hrt, vva, vals, 16);
      cl->v->ClearUnorderedAccessViewUint(cl, gh, ch, res, vals, nr, (nr && rva) ? rs : NULL);
    } else {
      FLOAT vals[4] = {0};
      if (vva) hostRead(hrt, vva, vals, 16);
      cl->v->ClearUnorderedAccessViewFloat(cl, gh, ch, res, vals, nr, (nr && rva) ? rs : NULL);
    }
  }
}

static __attribute__((noinline)) void d3d_list_label_wait(XnRuntime *rt, GfxXsCommandList *cl, uint64_t *g, uint32_t slot) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (slot == 71) {
    static _Atomic uint32_t wl_log = 0;
    if (__builtin_expect(atomic_load_explicit(&wl_log, memory_order_relaxed) < 12, 0)) {
      if (atomic_fetch_add_explicit(&wl_log, 1, memory_order_relaxed) < 12) {
        uint64_t caller = 0; hostRead(hrt, g[CPU_RSP], &caller, 8);
        OsModule *cm = osModuleAt(&rt->space, caller);
        rt_log("D3D12 List::slot71 caller=%s+0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx",
               cm ? cm->name : "?", cm ? (unsigned long long)(caller - cm->base) : 0ull,
               (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
      }
    }
    cl->v->WriteLabelX(cl, g[CPU_RDX], g[CPU_R8], (uint32_t)g[CPU_R9] | 1u);
  } else if (slot == 72) {
    static _Atomic uint32_t ts_log = 0;
    if (__builtin_expect(atomic_load_explicit(&ts_log, memory_order_relaxed) < 12, 0)) {
      if (atomic_fetch_add_explicit(&ts_log, 1, memory_order_relaxed) < 12) {
        uint64_t caller = 0; hostRead(hrt, g[CPU_RSP], &caller, 8);
        OsModule *cm = osModuleAt(&rt->space, caller);
        rt_log("D3D12 List::slot72 caller=%s+0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx",
               cm ? cm->name : "?", cm ? (unsigned long long)(caller - cm->base) : 0ull,
               (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9]);
      }
    }
    uint32_t wf = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
    if (wf & 3u) (void)gfxListWriteClock(cl->inner, g[CPU_RDX]);
    else (void)gfxListWriteLabel(cl->inner, g[CPU_RDX], 8u, g[CPU_R8]);
  } else {
    static _Atomic uint32_t wt_log = 0;
    uint64_t a4 = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
    if (__builtin_expect(atomic_load_explicit(&wt_log, memory_order_relaxed) < 12, 0)) {
      if (atomic_fetch_add_explicit(&wt_log, 1, memory_order_relaxed) < 12) {
        uint64_t caller = 0; hostRead(hrt, g[CPU_RSP], &caller, 8);
        OsModule *cm = osModuleAt(&rt->space, caller);
        rt_log("D3D12 List::slot%u caller=%s+0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx a4=0x%llx",
               slot, cm ? cm->name : "?", cm ? (unsigned long long)(caller - cm->base) : 0ull,
               (unsigned long long)g[CPU_RDX], (unsigned long long)g[CPU_R8], (unsigned long long)g[CPU_R9],
               (unsigned long long)a4);
      }
    }
    gfxListWaitValue(cl->inner, g[CPU_RDX], slot == 73 ? 4u : 8u, (uint32_t)g[CPU_R8],
                     slot == 73 ? (uint32_t)a4 : ~0ull, slot == 73 ? (uint32_t)g[CPU_R9] : g[CPU_R9]);
  }
}

static __attribute__((noinline)) void d3d_list_root_consts_large(XnRuntime *rt, GfxXsCommandList *cl, uint64_t *g, uint32_t slot, uint32_t n) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  uint32_t buf[64];
  hostRead(hrt, g[CPU_R9], buf, (uint64_t)n * 4ull);
  uint32_t dst_off = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
  if (slot == 39) cl->v->SetComputeRoot32BitConstants(cl, (uint32_t)g[CPU_RDX], n, buf, dst_off);
  else cl->v->SetGraphicsRoot32BitConstants(cl, (uint32_t)g[CPU_RDX], n, buf, dst_off);
}

static __attribute__((noinline)) void d3d_list_state_arrays(XnRuntime *rt, GfxXsCommandList *cl, uint64_t *g, uint32_t slot) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (slot == 21) {
    uint32_t n = xnAlarmLimit("viewports", (uint32_t)g[CPU_RDX], 16);
    D3D12_VIEWPORT vps[16];
    if (n && g[CPU_R8]) { hostRead(hrt, g[CPU_R8], vps, n * sizeof(D3D12_VIEWPORT)); cl->v->RSSetViewports(cl, n, vps); }
  } else if (slot == 22) {
    uint32_t n = xnAlarmLimit("scissor rectangles", (uint32_t)g[CPU_RDX], 16);
    D3D12_RECT rs[16];
    if (n && g[CPU_R8]) { hostRead(hrt, g[CPU_R8], rs, n * sizeof(D3D12_RECT)); cl->v->RSSetScissorRects(cl, n, rs); }
  } else if (slot == 48) {
    uint32_t n = xnAlarmLimit("vertex buffers in one call", (uint32_t)g[CPU_R8], 16);
    D3D12_VERTEX_BUFFER_VIEW vbv[16];
    if (n && g[CPU_R9]) { hostRead(hrt, g[CPU_R9], vbv, n * sizeof(D3D12_VERTEX_BUFFER_VIEW)); cl->v->IASetVertexBuffers(cl, (uint32_t)g[CPU_RDX], n, vbv); }
  }
}

// ---- ID3D12GraphicsCommandList6_XS (192 slots) ----
static void com_dispatch_d3d_list(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  if (d3d_slot_trap(rt, ctx, kind, slot)) return;
  (void)kind;
  GfxXsCommandList *cl = (GfxXsCommandList *)host_ptr;
  uint64_t *g = cpu_ctx_gpr(ctx);
  switch (slot) {
    /* ---- Hottest per-draw / per-dispatch register-only & small-payload slots ---- */
    case 35: { D3D12_GPU_DESCRIPTOR_HANDLE h = {g[CPU_R8]}; cl->v->SetComputeRootDescriptorTable(cl, (uint32_t)g[CPU_RDX], h); g[CPU_RAX] = 0; return; }
    case 36: { D3D12_GPU_DESCRIPTOR_HANDLE h = {g[CPU_R8]}; cl->v->SetGraphicsRootDescriptorTable(cl, (uint32_t)g[CPU_RDX], h); g[CPU_RAX] = 0; return; }
    case 37: cl->v->SetComputeRoot32BitConstant(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9]); g[CPU_RAX] = 0; return;
    case 38: cl->v->SetGraphicsRoot32BitConstant(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9]); g[CPU_RAX] = 0; return;
    case 39:
    case 40: {
      uint32_t n = (uint32_t)g[CPU_R8]; if (n > 64) n = 64;
      if (__builtin_expect(n && g[CPU_R9], 1)) {
        if (__builtin_expect(n <= 16u, 1)) {
          HostRt *hrt = m30GlueHostRt(rt->glue);
          uint32_t buf[16] = {0};
          hostRead(hrt, g[CPU_R9], buf, (uint64_t)n * 4ull);
          uint64_t dst_off = 0;
          hostRead(hrt, g[CPU_RSP] + 0x28ull, &dst_off, 8);
          if (slot == 39) cl->v->SetComputeRoot32BitConstants(cl, (uint32_t)g[CPU_RDX], n, buf, (uint32_t)dst_off);
          else cl->v->SetGraphicsRoot32BitConstants(cl, (uint32_t)g[CPU_RDX], n, buf, (uint32_t)dst_off);
        } else {
          d3d_list_root_consts_large(rt, cl, g, slot, n);
        }
      }
      g[CPU_RAX] = 0; return;
    }
    case 41: cl->v->SetComputeRootConstantBufferView(cl, (uint32_t)g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
    case 42: cl->v->SetGraphicsRootConstantBufferView(cl, (uint32_t)g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
    case 43: cl->v->SetComputeRootShaderResourceView(cl, (uint32_t)g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
    case 44: cl->v->SetGraphicsRootShaderResourceView(cl, (uint32_t)g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
    case 45: cl->v->SetComputeRootUnorderedAccessView(cl, (uint32_t)g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
    case 46: cl->v->SetGraphicsRootUnorderedAccessView(cl, (uint32_t)g[CPU_RDX], g[CPU_R8]); g[CPU_RAX] = 0; return;
    case 25: cl->v->SetPipelineState(cl, com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_PSO)); g[CPU_RAX] = 0; return;
    case 33: cl->v->SetComputeRootSignature(cl, com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RS)); g[CPU_RAX] = 0; return;
    case 34: cl->v->SetGraphicsRootSignature(cl, com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RS)); g[CPU_RAX] = 0; return;
    case 20: cl->v->IASetPrimitiveTopology(cl, (uint32_t)g[CPU_RDX]); g[CPU_RAX] = 0; return;
    case 24: cl->v->OMSetStencilRef(cl, (uint32_t)g[CPU_RDX]); g[CPU_RAX] = 0; return;
    case 12:
    case 13: {
      atomic_fetch_add_explicit(&rt->stat_draws, 1, memory_order_relaxed);
      if (__builtin_expect(atomic_load_explicit(&rt->probe_video_armed, memory_order_relaxed) |
                           atomic_load_explicit(&rt->probe_load_armed, memory_order_relaxed), 0)) {
        d3d_list_draw_probe(rt, cl);
      }
      HostRt *hrt = m30GlueHostRt(rt->glue);
      if (slot == 12) {
        uint64_t a4 = 0; hostRead(hrt, g[CPU_RSP] + 0x28ull, &a4, 8);
        cl->v->DrawInstanced(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9], (uint32_t)a4);
      } else {
        uint64_t stk[2];
        d3d_read_stack_u64s(hrt, g[CPU_RSP], 4, stk, 2);
        cl->v->DrawIndexedInstanced(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9], (int32_t)stk[0], (uint32_t)stk[1]);
      }
      g[CPU_RAX] = 0; return;
    }
    case 14:   // Dispatch
      atomic_fetch_add_explicit(&rt->stat_dispatches, 1, memory_order_relaxed);
      cl->v->Dispatch(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9]); g[CPU_RAX] = 0; return;
    case 80: { // DispatchX(ThreadOrGroupX, Y, Z, Flags)
      uint32_t dflags = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      atomic_fetch_add_explicit(&rt->stat_dispatches, 1, memory_order_relaxed);
      cl->v->DispatchX(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9], dflags);
      g[CPU_RAX] = 0; return;
    }
    case 100: { // DispatchMeshX(this, uint32 x@RDX, uint64 flags@R8, uint64 indirect_va@R9, uint64 payload@stack4)
      uint64_t a4 = d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      cl->v->DispatchMeshX(cl, (uint32_t)g[CPU_RDX], g[CPU_R8], g[CPU_R9], a4);
      g[CPU_RAX] = 0; return;
    }
    case 129: // DispatchMesh
      cl->v->DispatchMesh(cl, (uint32_t)g[CPU_RDX], (uint32_t)g[CPU_R8], (uint32_t)g[CPU_R9]); g[CPU_RAX] = 0; return;
    case 26: d3d_list_resource_barrier(rt, cl, obj_va, g); g[CPU_RAX] = 0; return;
    case 146: d3d_list_enhanced_barrier(rt, cl, obj_va, g); g[CPU_RAX] = 0; return;
    case 47: {
      D3D12_INDEX_BUFFER_VIEW ibv = {0};
      if (g[CPU_RDX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX], &ibv, sizeof ibv);
      cl->v->IASetIndexBuffer(cl, g[CPU_RDX] ? &ibv : NULL);
      g[CPU_RAX] = 0; return;
    }
    case 48: {
      uint32_t n = (uint32_t)g[CPU_R8];
      if (__builtin_expect(n == 1u && g[CPU_R9], 1)) {
        D3D12_VERTEX_BUFFER_VIEW vbv = {0};
        hostRead(m30GlueHostRt(rt->glue), g[CPU_R9], &vbv, sizeof vbv);
        cl->v->IASetVertexBuffers(cl, (uint32_t)g[CPU_RDX], 1u, &vbv);
      } else {
        d3d_list_state_arrays(rt, cl, g, 48);
      }
      g[CPU_RAX] = 0; return;
    }
    case 21:
    case 22: {
      if (__builtin_expect((uint32_t)g[CPU_RDX] == 1u && g[CPU_R8], 1)) {
        HostRt *hrt = m30GlueHostRt(rt->glue);
        if (slot == 21) { D3D12_VIEWPORT vp = {0}; hostRead(hrt, g[CPU_R8], &vp, sizeof vp); cl->v->RSSetViewports(cl, 1u, &vp); }
        else { D3D12_RECT rc = {0}; hostRead(hrt, g[CPU_R8], &rc, sizeof rc); cl->v->RSSetScissorRects(cl, 1u, &rc); }
      } else {
        d3d_list_state_arrays(rt, cl, g, slot);
      }
      g[CPU_RAX] = 0; return;
    }
    case 50: { // OMSetRenderTargets(this, nRT, *rtvs, single, *dsv)
      HostRt *hrt = m30GlueHostRt(rt->glue);
      uint32_t n = (uint32_t)g[CPU_RDX]; if (n > 8) n = 8;
      D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8] = {{0}}, dsv = {0};
      uint64_t dsv_va = 0; hostRead(hrt, g[CPU_RSP] + 0x28ull, &dsv_va, 8);
      if (n && g[CPU_R8]) hostRead(hrt, g[CPU_R8], rtvs, (g[CPU_R9] ? 1u : n) * 8ull);
      if (dsv_va) hostRead(hrt, dsv_va, &dsv, 8);
      cl->v->OMSetRenderTargets(cl, n, (n && g[CPU_R8]) ? rtvs : NULL, (D3D12_BOOL)g[CPU_R9], dsv_va ? &dsv : NULL);
      g[CPU_RAX] = 0; return;
    }
    case 56: case 57: case 58: // PIX SetMarker / BeginEvent / EndEvent (never emit GPU barrier!)
    case 59: case 60:          // PIX InsertGpuMarker / InsertTimingMarker (count first!)
      d3d_note_pix_marker(rt, m30GlueHostRt(rt->glue), 0, slot, g);
      g[CPU_RAX] = 0; return;
    case 101: // DriverHintX(this, feature@RDX, value@R8)
      gfxConsoleNoteDriverHint(&rt->console_state, 0, g[CPU_RDX], g[CPU_R8]);
      g[CPU_RAX] = 0; return;
    case 126: { // RSSetShadingRate(this, baseShadingRate@RDX, pCombiners@R8)
      uint32_t comb[2] = {0, 0};
      if (g[CPU_R8]) hostRead(m30GlueHostRt(rt->glue), g[CPU_R8], comb, sizeof comb);
      gfxConsoleNoteShadingRate(&rt->console_state, (uint32_t)g[CPU_RDX], comb[0], comb[1]);
      g[CPU_RAX] = 0; return;
    }
    case 127: // RSSetShadingRateImage(this, shadingRateImage@RDX)
      gfxConsoleNoteShadingRateImage(&rt->console_state, g[CPU_RDX]);
      g[CPU_RAX] = 0; return;
    case 128: // RSSetShadingRateX(this, shadingRateSettings@RDX)
      atomic_fetch_add_explicit(&rt->console_state.rs_shading_rate_x_calls, 1u, memory_order_relaxed);
      g[CPU_RAX] = 0; return;
    case 142: // OMSetSampleMaskX(this, QuadSampleMask@RDX)
      gfxSetSampleMaskX(cl->inner, g[CPU_RDX]);
      gfxConsoleNoteSampleMaskX(&rt->console_state, g[CPU_RDX]);
      g[CPU_RAX] = 0; return;
    case 28: case 29: case 30: // BeginQuery, EndQuery, ResolveQueryData
    case 31: // SetPredication (the game never calls it)
    case 75: // SetPixelShaderDepthForceZOrderX
      if (slot <= 30) {
        uint32_t type = (uint32_t)g[CPU_R8];
        atomic_fetch_add_explicit(&rt->console_state.query_types[slot - 28][type < 15 ? type : 15], 1, memory_order_relaxed);
      } else if (slot == 31) {
        xnAlarmLooked(XN_ALARM_QUERY_UNANSWERED, 1);
        xnAlarmBad(XN_ALARM_QUERY_UNANSWERED, "SetPredication", 1, "buffer 0x%llx", (unsigned long long)g[CPU_RDX]);
      }
      atomic_fetch_add_explicit(&rt->console_state.query_calls[slot == 75 ? 4 : slot - 28], 1, memory_order_relaxed);
      if (slot <= 30) {
        void *qh = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_QHEAP);
        if (slot == 28) cl->v->BeginQuery(cl, qh, (UINT)g[CPU_R8], (UINT)g[CPU_R9]);
        else if (slot == 29) cl->v->EndQuery(cl, qh, (UINT)g[CPU_R8], (UINT)g[CPU_R9]);
        else {
          uint64_t stk[3];   // count, destination, offset
          d3d_read_stack_u64s(m30GlueHostRt(rt->glue), g[CPU_RSP], 4, stk, 3);
          cl->v->ResolveQueryData(cl, qh, (UINT)g[CPU_R8], (UINT)g[CPU_R9], (UINT)stk[0], com_unwrap_proxy(rt, stk[1], COM_KIND_D3D_RES), stk[2]);
        }
      }
      g[CPU_RAX] = 0; return;
    case 4: case 5: case 6:
      g[CPU_RAX] = 0; return;
    case 148: { // AllocateUpload(this, size, alignment) -> void * (GPU-mapped upload scratch!)
      g[CPU_RAX] = rt_alloc_upload_ring(rt, g[CPU_RDX], g[CPU_R8]);
      return;
    }

    /* ---- Lifecycle, copies, clears, indirect, labels ---- */
    case 0:
      if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }
      cl->v->AddRef(cl); hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
    case 1: g[CPU_RAX] = cl->v->AddRef(cl); return;
    case 2: {
      uint32_t rc = cl->v->Release(cl);
      if (rc == 0) {
        gfxSplitBarrierCloseList(&rt->split_tracker, &rt->console_state, obj_va);
        com_release_proxy(rt, obj_va);
      }
      g[CPU_RAX] = rc; return;
    }
    case 7:
      if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &rt->guest_d3d_dev_va, 8); }
      g[CPU_RAX] = 0; return;
    case 8: g[CPU_RAX] = cl->v->GetType(cl); return;
    case 9:
      gfxSplitBarrierCloseList(&rt->split_tracker, &rt->console_state, obj_va);
      g[CPU_RAX] = (uint64_t)(uint32_t)cl->v->Close(cl); return;
    case 10:   // Reset(this, alloc, pso)
    case 139: { // ResetX(this, alloc, pso, flags@R9)
      gfxSplitBarrierCloseList(&rt->split_tracker, &rt->console_state, obj_va);
      if (slot == 139u) gfxConsoleNoteResetX(&rt->console_state, (uint32_t)g[CPU_R9]);
      void *al = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_ALLOC);
      void *pso = com_unwrap_proxy(rt, g[CPU_R8], COM_KIND_D3D_PSO);
      g[CPU_RAX] = (uint64_t)(uint32_t)cl->v->Reset(cl, al, pso); return;
    }
    case 11: cl->v->ClearState(cl, com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_PSO)); g[CPU_RAX] = 0; return;
    case 15: { // CopyBufferRegion
      void *dst = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      void *src = com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_D3D_RES);
      if (dst && src) {
        uint64_t stk[2];
        d3d_read_stack_u64s(m30GlueHostRt(rt->glue), g[CPU_RSP], 4, stk, 2);
        cl->v->CopyBufferRegion(cl, dst, g[CPU_R8], src, stk[0], stk[1]);
      }
      g[CPU_RAX] = 0; return;
    }
    case 16:
    case 85: d3d_list_copy_tex_region(rt, cl, g, slot); g[CPU_RAX] = 0; return;
    case 62: { // CopyMemoryToMemoryX(this, dst_va, src_va, bytes, flags@stack[4])
      uint32_t cflags = (uint32_t)d3d_read_stack_u64(rt, g[CPU_RSP], 4);
      gfxConsoleNoteCopyCmdFlags(&rt->console_state, cflags);
      gfxCopyMemory(cl->inner, g[CPU_RDX], g[CPU_R8], g[CPU_R9]);
      g[CPU_RAX] = 0; return;
    }
    case 17:   // CopyResource(this, dst, src)
    case 86: { // CopyResourceX(this, dst, src, flags@R9)
      if (slot == 86u) gfxConsoleNoteCopyCmdFlags(&rt->console_state, (uint32_t)g[CPU_R9]);
      void *dst = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      void *src = com_unwrap_proxy(rt, g[CPU_R8], COM_KIND_D3D_RES);
      if (xnAlarmPlant("call")) src = NULL;
      xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
      if (dst && src) cl->v->CopyResource(cl, dst, src);
      else xnAlarmBad(XN_ALARM_CALL_SKIPPED, "CopyResource", 1, "target 0x%llx %s, source 0x%llx %s", (unsigned long long)g[CPU_RDX], dst ? "known" : "unknown",
                      (unsigned long long)g[CPU_R8], src ? "known" : "unknown");
      g[CPU_RAX] = 0; return;
    }
    case 19: { // ResolveSubresource
      void *dst = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      void *src = com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_D3D_RES);
      if (dst && src) {
        uint64_t stk[2];
        d3d_read_stack_u64s(m30GlueHostRt(rt->glue), g[CPU_RSP], 4, stk, 2);
        cl->v->ResolveSubresource(cl, dst, (uint32_t)g[CPU_R8], src, (uint32_t)stk[0], (uint32_t)stk[1]);
      } else {
        xnAlarmBad(XN_ALARM_CALL_SKIPPED, "ResolveSubresource", 1, "unknown %s", dst ? "source" : "target");
      }
      xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
      g[CPU_RAX] = 0; return;
    }
    case 23: { // OMSetBlendFactor
      FLOAT f[4] = {0};
      if (g[CPU_RDX]) { hostRead(m30GlueHostRt(rt->glue), g[CPU_RDX], f, 16); cl->v->OMSetBlendFactor(cl, f); }
      else xnAlarmBad(XN_ALARM_CALL_SKIPPED, "OMSetBlendFactor, no factor given, the old one stays", 1, "null pointer");
      xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
      g[CPU_RAX] = 0; return;
    }
    case 32: { // SetDescriptorHeaps
      uint32_t n = (uint32_t)g[CPU_RDX]; if (n > 4) n = 4;
      uint64_t gvas[4]; void *hs[4]; uint32_t valid = 0;
      if (n && g[CPU_R8]) {
        hostRead(m30GlueHostRt(rt->glue), g[CPU_R8], gvas, n * 8ull);
        for (uint32_t i = 0; i < n; i++) {
          void *h = com_unwrap_proxy(rt, gvas[i], COM_KIND_D3D_HEAP);
          if (h) hs[valid++] = h;
          else xnAlarmBad(XN_ALARM_CALL_SKIPPED, "SetDescriptorHeaps, unknown heap", 1, "0x%llx", (unsigned long long)gvas[i]);
        }
      }
      if (valid) cl->v->SetDescriptorHeaps(cl, valid, hs);
      g[CPU_RAX] = 0; return;
    }
    case 51: case 52: case 53: case 54:
      d3d_list_clears(rt, ctx, cl, g, slot); g[CPU_RAX] = 0; return;
    case 55: { // DiscardResource(this, pResource, pRegion) — skip DontCare if pRegion != NULL
      void *res = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_RES);
      xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
      if (!res) xnAlarmBad(XN_ALARM_CALL_SKIPPED, "DiscardResource", 1, "unknown resource 0x%llx", (unsigned long long)g[CPU_RDX]);
      if (res && !g[CPU_R8]) cl->v->DiscardResource(cl, res, NULL);
      g[CPU_RAX] = 0; return;
    }
    case 69:            // FlushPipelineX
    case 131: case 132: // SyncTopOfPipeX, SyncBottomOfPipeX
      gfxListStageBarrier(cl->inner, EXEC_STAGE_ALL, EXEC_STAGE_ALL);
      g[CPU_RAX] = 0; return;
    case 61: { // ExecuteIndirect(this, sig, maxCnt, argBuf, argOff, cntBuf, cntOff)
      void *sig = com_unwrap_proxy(rt, g[CPU_RDX], COM_KIND_D3D_CMDSIG);
      void *ab  = com_unwrap_proxy(rt, g[CPU_R9], COM_KIND_D3D_RES);
      if (sig && ab) {
        uint64_t stk[3];
        d3d_read_stack_u64s(m30GlueHostRt(rt->glue), g[CPU_RSP], 4, stk, 3);
        void *cb = com_unwrap_proxy(rt, stk[1], COM_KIND_D3D_RES);
        if (stk[1] && !cb) xnAlarmBad(XN_ALARM_CALL_SKIPPED, "ExecuteIndirect, unknown count buffer, runs without it", 1, "0x%llx", (unsigned long long)stk[1]);
        cl->v->ExecuteIndirect(cl, sig, (uint32_t)g[CPU_R8], ab, stk[0], cb, stk[2]);
      } else {
        xnAlarmBad(XN_ALARM_CALL_SKIPPED, "ExecuteIndirect", 1, "unknown %s", sig ? "argument buffer" : "signature");
      }
      xnAlarmLooked(XN_ALARM_CALL_SKIPPED, 1);
      g[CPU_RAX] = 0; return;
    }
    case 70: { // OMSetDepthBounds(this, float min@XMM1, float max@XMM2)
      cl->v->OMSetDepthBounds(cl, d3d_arg_f32(ctx, 1), d3d_arg_f32(ctx, 2));
      g[CPU_RAX] = 0; return;
    }
    case 71: case 72: case 73: case 74:
      d3d_list_label_wait(rt, cl, g, slot); g[CPU_RAX] = 0; return;
    default:
      d3d_log_unimpl(rt, ctx, "ID3D12GraphicsCommandList6_XS", slot);
      g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
  }
}

// ---- Child D3D12.x Objects: Allocator, Fence, Resource, DescHeap, RootSig, PSO, CmdSig, QHeap, MemHeap, Blob ----
static void com_dispatch_d3d_child(XnRuntime *rt, cpu_ctx *ctx, uint32_t kind, uint32_t slot, uint64_t obj_va, void *host_ptr) {
  if (d3d_slot_trap(rt, ctx, kind, slot)) return;
  uint64_t *g = cpu_ctx_gpr(ctx);
  HostRt *hrt = m30GlueHostRt(rt->glue);

  if (kind == COM_KIND_D3D_ALLOC) {
    GfxXsAllocator *al = (GfxXsAllocator *)host_ptr;
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } al->v->AddRef(al); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = al->v->AddRef(al); return;
      case 2: { uint32_t rc = al->v->Release(al); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 4: case 5: case 6: g[CPU_RAX] = 0; return;
      case 7: if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(hrt, g[CPU_R8], &rt->guest_d3d_dev_va, 8); } g[CPU_RAX] = 0; return;
      case 8: g[CPU_RAX] = (uint64_t)(uint32_t)al->v->Reset(al); return;
      case 9: g[CPU_RAX] = 0; return; // SetCustomAllocationCallbackX
      default: d3d_log_unimpl(rt, ctx, "ID3D12CommandAllocator", slot); g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
  if (kind == COM_KIND_D3D_FENCE) {
    GfxXsFence *f = (GfxXsFence *)host_ptr;
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } f->v->AddRef(f); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = f->v->AddRef(f); return;
      case 2: { uint32_t rc = f->v->Release(f); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 4: case 5: case 6: g[CPU_RAX] = 0; return;
      case 7: if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(hrt, g[CPU_R8], &rt->guest_d3d_dev_va, 8); } g[CPU_RAX] = 0; return;
      case 8: g[CPU_RAX] = f->v->GetCompletedValue(f); return;
      case 9: g[CPU_RAX] = (uint64_t)(uint32_t)f->v->SetEventOnCompletion(f, g[CPU_RDX], (HANDLE)(uintptr_t)g[CPU_R8]); return;
      case 10: g[CPU_RAX] = (uint64_t)(uint32_t)f->v->Signal(f, g[CPU_RDX]); return;
      case 12: g[CPU_RAX] = (uint64_t)(uintptr_t)f->v->GetCpuAddressX(f); return;
      default: d3d_log_unimpl(rt, ctx, "ID3D12Fence", slot); g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
  if (kind == COM_KIND_D3D_RES) {
    GfxXsResource *res = (GfxXsResource *)host_ptr;
    if (slot == 10) { // GetDesc(ret, This)
      uint64_t ret_va = g[CPU_RCX];
      D3D12_RESOURCE_DESC d = {0};
      res->v->GetDesc(res, &d);
      if (ret_va) hostWrite(hrt, ret_va, &d, sizeof d);
      g[CPU_RAX] = ret_va; return;
    }
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } res->v->AddRef(res); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = res->v->AddRef(res); return;
      case 2: { uint32_t rc = res->v->Release(res); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 4: case 5: case 6: g[CPU_RAX] = 0; return;
      case 7: if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(hrt, g[CPU_R8], &rt->guest_d3d_dev_va, 8); } g[CPU_RAX] = 0; return;
      case 8: { // Map(this, subres, *readRange, **ppData)
        D3D12_RANGE rr = {0};
        if (g[CPU_R8]) hostRead(hrt, g[CPU_R8], &rr, sizeof rr);
        void *p = NULL;
        HRESULT hr = res->v->Map(res, (uint32_t)g[CPU_RDX], g[CPU_R8] ? &rr : NULL, &p);
        uint64_t pva = (uint64_t)(uintptr_t)p;
        if (XN_SUCCEEDED(hr) && g[CPU_R9]) hostWrite(hrt, g[CPU_R9], &pva, 8);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      case 9: res->v->Unmap(res, (uint32_t)g[CPU_RDX], NULL); g[CPU_RAX] = 0; return;
      case 11: g[CPU_RAX] = res->v->GetGPUVirtualAddress(res); return;
      case 14: { // GetHeapProperties
        D3D12_HEAP_PROPERTIES hp = {0}; UINT flags = 0;
        HRESULT hr = res->v->GetHeapProperties(res, g[CPU_RDX] ? &hp : NULL, g[CPU_R8] ? &flags : NULL);
        if (XN_SUCCEEDED(hr) && g[CPU_RDX]) hostWrite(hrt, g[CPU_RDX], &hp, sizeof hp);
        if (XN_SUCCEEDED(hr) && g[CPU_R8])  hostWrite(hrt, g[CPU_R8], &flags, 4);
        g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
      }
      default: d3d_log_unimpl(rt, ctx, "ID3D12Resource", slot); g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
  if (kind == COM_KIND_D3D_HEAP) {
    GfxXsDescHeap *dh = (GfxXsDescHeap *)host_ptr;
    if (slot == 8) { // GetDesc(ret, This)
      uint64_t ret_va = g[CPU_RCX];
      D3D12_DESCRIPTOR_HEAP_DESC d = {0};
      dh->v->GetDesc(dh, &d);
      if (ret_va) hostWrite(hrt, ret_va, &d, sizeof d);
      g[CPU_RAX] = ret_va; return;
    }
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } dh->v->AddRef(dh); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = dh->v->AddRef(dh); return;
      case 2: { uint32_t rc = dh->v->Release(dh); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 4: case 5: case 6: g[CPU_RAX] = 0; return;
      case 7: if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(hrt, g[CPU_R8], &rt->guest_d3d_dev_va, 8); } g[CPU_RAX] = 0; return;
      case 9: { // Console ABI: GetCPUDescriptorHandleForHeapStart returns 8B handle in RAX
        D3D12_CPU_DESCRIPTOR_HANDLE h = dh->v->GetCPUDescriptorHandleForHeapStart(dh);
        g[CPU_RAX] = h.ptr; return;
      }
      case 10: { // Console ABI: GetGPUDescriptorHandleForHeapStart returns 8B handle in RAX
        D3D12_GPU_DESCRIPTOR_HANDLE h = dh->v->GetGPUDescriptorHandleForHeapStart(dh);
        g[CPU_RAX] = h.ptr; return;
      }
      default: d3d_log_unimpl(rt, ctx, "ID3D12DescriptorHeap", slot); g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
  if (kind == COM_KIND_D3D_MEMHEAP) {
    ID3D12Heap *hp = (ID3D12Heap *)host_ptr;
    if (slot == 8) {
      uint64_t ret_va = g[CPU_RCX];
      D3D12_HEAP_DESC d = {0};
      hp->v->GetDesc(hp, &d);
      if (ret_va) hostWrite(hrt, ret_va, &d, sizeof d);
      g[CPU_RAX] = ret_va; return;
    }
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } hp->v->AddRef(hp); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = hp->v->AddRef(hp); return;
      case 2: { uint32_t rc = hp->v->Release(hp); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 4: case 5: case 6: g[CPU_RAX] = 0; return;
      default: g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
  if (kind == COM_KIND_D3D_RS || kind == COM_KIND_D3D_PSO || kind == COM_KIND_D3D_CMDSIG || kind == COM_KIND_D3D_QHEAP) {
    IUnknown *u = (IUnknown *)host_ptr;
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } u->v->AddRef(u); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = u->v->AddRef(u); return;
      case 2: { uint32_t rc = u->v->Release(u); if (rc == 0) com_release_proxy(rt, obj_va); g[CPU_RAX] = rc; return; }
      case 4: case 5: case 6: g[CPU_RAX] = 0; return;
      case 7: if (g[CPU_R8]) { rt->xs_dev->v->AddRef(rt->xs_dev); hostWrite(hrt, g[CPU_R8], &rt->guest_d3d_dev_va, 8); } g[CPU_RAX] = 0; return;
      default: d3d_log_unimpl(rt, ctx, "D3D12Child", slot); g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
  if (kind == COM_KIND_D3D_BLOB) {
    XnGuestBlob *b = (XnGuestBlob *)host_ptr;
    switch (slot) {
      case 0: if (!g[CPU_R8]) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; } atomic_fetch_add(&b->refs, 1); hostWrite(hrt, g[CPU_R8], &obj_va, 8); g[CPU_RAX] = 0; return;
      case 1: g[CPU_RAX] = atomic_fetch_add(&b->refs, 1) + 1; return;
      case 2: { uint32_t rc = atomic_fetch_sub(&b->refs, 1) - 1; if (rc == 0) { com_release_proxy(rt, obj_va); if (b->guest_va) hostFree(hrt, b->guest_va); free(b); } g[CPU_RAX] = rc; return; }
      case 3: g[CPU_RAX] = b->guest_va; return; // GetBufferPointer
      case 4: g[CPU_RAX] = b->bytes; return;    // GetBufferSize
      default: g[CPU_RAX] = (uint64_t)(uint32_t)E_NOTIMPL; return;
    }
  }
}

static void dyn_d3d12_create_device_live(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                         const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  // Real console signature: CreateDevice(IUnknown *pAdapter, const CreateDeviceParams *pParams, REFIID riid, void **ppvDevice)
  uint64_t adapter_va = g[CPU_RCX], params_va = g[CPU_RDX], riid_va = g[CPU_R8], ppv_va = g[CPU_R9];
  char gstr[40] = "(null)";
  if (riid_va) {
    uint8_t gb[16] = {0};
    hostRead(m30GlueHostRt(rt->glue), riid_va, gb, 16);
    fmt_guid_le(gb, gstr);
  }
  uint32_t ver = 0;
  if (params_va) hostRead(m30GlueHostRt(rt->glue), params_va, &ver, 4);
  rt_log("=== D3D12XboxCreateDevice(adapter=0x%llx, params=0x%llx(ver=0x%x), riid=%s, ppv=0x%llx) ===",
         (unsigned long long)adapter_va, (unsigned long long)params_va, ver, gstr, (unsigned long long)ppv_va);
  if (!ppv_va) { g[CPU_RAX] = (uint64_t)(uint32_t)E_POINTER; return; }

  os_unfair_lock_lock(&rt->com_mu);
  if (!rt->xs_dev) {
    GfxConfig gc = {
      .reflect = d3d_reflect_cb,
      .fault = on_gfx_fault,
      .log = d3d_log_cb,
      .set_event = d3d_set_event_cb,
      .ctx = rt,
      .queues = 8,
      .view_rows = 262144,
      .sampler_rows = 4096,
      .timestamp_hz = 1000000000ull,
      .lazy_pso = 1,
      .async_pso = rt->async_pso,
      .packed_shader = execHasPackedShader,
    };
    ID3D12Device2 *inner = NULL;
    HRESULT hr = gfxCreateDevice(rt->mem, rt->tex, rt->exec, &gc, &IID_ID3D12Device2, (void **)&inner);
    if (XN_FAILED(hr) || !inner) {
      os_unfair_lock_unlock(&rt->com_mu);
      rt_log("FATAL: gfxCreateDevice failed (0x%08x)", (unsigned)hr);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }
    gfxOwnRows(inner, (g_xn_config.texmem_parts & XN_TEXMEM_OWN_ROWS) != 0);
    const char *stage_kept = getenv("XNATIVE_STAGE_KEPT");
    if (stage_kept) g_xn_stage_kept = atoi(stage_kept) != 0;
    { const char *lb = getenv("XNATIVE_LATE_BLACK"); if (lb && *lb) g_xn_late_black = atoi(lb) > 1 ? 2u : atoi(lb) == 1; }
    { const char *whole = getenv("XNATIVE_STAGED_WHOLE"); if (whole && *whole) g_xn_staged_whole = atoi(whole) != 0; }
    const char *stage_busy = getenv("XNATIVE_STAGE_BUSY_ROW");
    if (stage_busy && *stage_busy) g_xn_stage_busy_row = atoi(stage_busy) != 0;
    fprintf(stderr, "[SWITCHES] HOME_LEVELS 1\n");
    {
      extern uint32_t g_xn_full_masks, g_xn_shader_alt, g_xn_ray_own, g_xn_queries_told;
      g_xn_queries_told = 1u;
      g_xn_full_masks = xnMatchStart("XNATIVE_FULL_MASKS", 1u, g_xn_full_masks, 2u);
      char shaders[1024]; const int have = xnMatchShaders(shaders, sizeof shaders);
      g_xn_shader_alt = xnMatchStart("XNATIVE_SHADER_ALT_SET", have ? 1u : g_xn_shader_alt, g_xn_shader_alt, 3u);
      g_xn_ray_own = xnMatchStart("XNATIVE_RAY_OWN", have && g_xn_shader_alt == 1u ? 0u : g_xn_ray_own, g_xn_ray_own, 1023u);
      extern uint32_t g_xn_quick_bind;
      fprintf(stderr, "[SWITCHES] LOADED_FAST 1 QUICK_BIND %u RT_QUICK 2 RT_OVER_FAST 1 RT_FREED 1 MATCH_WINMAC %d\n", g_xn_quick_bind, xnMatchWinMac());   // [RT_PLACES_ON] says so itself
      if (xnMatchWinMac()) fprintf(stderr, "[MATCH_WINMAC] on, not the exact picture: WIDE_GRID 0 FULL_MASKS %u RT_QUICK 2 RAY_OWN %u SHADER_ALT %u QUERIES_TOLD 1 BAR_PLAIN 0 BIND_AHEAD 1 RT_OVER_FAST 1\n", g_xn_full_masks, g_xn_ray_own, g_xn_shader_alt);
      { char looks[2048]; xnLooksLine(kXnLooks, getenv, looks, sizeof looks); fprintf(stderr, "%s\n", looks); }   // xn_looks.h: XNATIVE_FASTER_LOOKS and every look switch, by where its start value comes from
    }
    GfxXsDevice *xs = NULL;
    hr = gfxXsWrapDevice(inner, &xs);
    if (XN_FAILED(hr) || !xs) {
      inner->v->Release(inner);
      os_unfair_lock_unlock(&rt->com_mu);
      g[CPU_RAX] = (uint64_t)(uint32_t)hr; return;
    }
    gfxXsSetTrapHandler(xs, on_xs_trap_log, rt);
    com_register_kind_locked(rt, COM_KIND_D3D_DEV,     "ID3D12Device11_XS",            160, com_dispatch_d3d_dev);
    com_register_kind_locked(rt, COM_KIND_D3D_QUEUE,   "ID3D12CommandQueue_XS",        64,  com_dispatch_d3d_queue);
    com_register_kind_locked(rt, COM_KIND_D3D_LIST,    "ID3D12GraphicsCommandList6_XS",192, com_dispatch_d3d_list);
    com_register_kind_locked(rt, COM_KIND_D3D_ALLOC,   "ID3D12CommandAllocator",       16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_FENCE,   "ID3D12Fence",                  16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_RES,     "ID3D12Resource",               32,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_HEAP,    "ID3D12DescriptorHeap",         16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_RS,      "ID3D12RootSignature",          16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_PSO,     "ID3D12PipelineState",          16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_CMDSIG,  "ID3D12CommandSignature",       16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_QHEAP,   "ID3D12QueryHeap",              16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_MEMHEAP, "ID3D12Heap",                   16,  com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_D3D_BLOB,    "ID3DBlob",                     8,   com_dispatch_d3d_child);
    com_register_kind_locked(rt, COM_KIND_DXGI_DEV,    "IDXGIDevice",                  16,  com_dispatch_dxgi);
    com_register_kind_locked(rt, COM_KIND_DXGI_ADAPTER,"IDXGIAdapter",                 24,  com_dispatch_dxgi);
    com_register_kind_locked(rt, COM_KIND_DXGI_OUTPUT, "IDXGIOutput",                  24,  com_dispatch_dxgi);
    com_register_kind_locked(rt, COM_KIND_DXGI_FACTORY,"IDXGIFactory",                 28,  com_dispatch_dxgi);

    uint64_t iw[6] = {0, 1, 0, 0, 0, 0}; // [dev + 0x18] = 1 (inline CBV kill switch!)
    rt->guest_d3d_dev_va = com_alloc_proxy_locked(rt, COM_KIND_D3D_DEV, xs, iw, 1);
    atomic_store_explicit(&rt->inner_gfx_dev, inner, memory_order_release);
    rt->xs_dev = xs;
  }
  rt->xs_dev->v->AddRef(rt->xs_dev);
  uint64_t proxy_va = rt->guest_d3d_dev_va;
  os_unfair_lock_unlock(&rt->com_mu);

  hostWrite(m30GlueHostRt(rt->glue), ppv_va, &proxy_va, 8);
  rt_log("=== D3D12XboxCreateDevice -> S_OK Metal 4 guest_proxy=0x%llx ([+0x18]=1) ===", (unsigned long long)proxy_va);
  g[CPU_RAX] = 0;
}

static HRESULT d3d_serialize_rs_desc_guest(XnRuntime *rt, uint64_t desc_va, uint32_t version, uint64_t ppblob_va) {
  HostRt *hrt = m30GlueHostRt(rt->glue);
  if (!desc_va || !ppblob_va) return E_INVALIDARG;
  D3D12_ROOT_SIGNATURE_DESC gd = {0};
  if (hostRead(hrt, desc_va, &gd, sizeof gd) != 0) { rt_log("  RS err: hostRead desc"); return E_INVALIDARG; }
  if (gd.NumParameters > 64 || gd.NumStaticSamplers > 2048) { rt_log("  RS err: counts np=%u ns=%u", gd.NumParameters, gd.NumStaticSamplers); return E_INVALIDARG; }

  D3D12_ROOT_PARAMETER params[64];
  D3D12_DESCRIPTOR_RANGE *ranges_alloc[64] = {0};
  memset(params, 0, sizeof params);
  if (gd.NumParameters && gd.pParameters) {
    if (hostRead(hrt, (uint64_t)(uintptr_t)gd.pParameters, params, gd.NumParameters * sizeof(D3D12_ROOT_PARAMETER)) != 0) {
      rt_log("  RS err: hostRead params np=%u ptr=0x%llx", gd.NumParameters, (unsigned long long)(uintptr_t)gd.pParameters);
      return E_INVALIDARG;
    }
    for (UINT i = 0; i < gd.NumParameters; i++) {
      if (params[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        UINT nr = params[i].DescriptorTable.NumDescriptorRanges;
        uint64_t rva = (uint64_t)(uintptr_t)params[i].DescriptorTable.pDescriptorRanges;
        if (nr > 4096) { rt_log("  RS err: param[%u] nr=%u > 4096", i, nr); for (UINT j = 0; j < i; j++) free(ranges_alloc[j]); return E_INVALIDARG; }
        D3D12_DESCRIPTOR_RANGE *dr = nr ? calloc(nr, sizeof *dr) : NULL;
        if (nr && !dr) { for (UINT j = 0; j < i; j++) free(ranges_alloc[j]); return E_OUTOFMEMORY; }
        ranges_alloc[i] = dr;
        if (nr && rva) {
          if (version == 2) {
            typedef struct { UINT RangeType, NumDescriptors, BaseShaderRegister, RegisterSpace, Flags, Offset; } Range1;
            Range1 *r1 = calloc(nr, sizeof *r1);
            if (!r1 || hostRead(hrt, rva, r1, nr * sizeof *r1) != 0) {
              free(r1); for (UINT j = 0; j <= i; j++) free(ranges_alloc[j]); return E_INVALIDARG;
            }
            for (UINT k = 0; k < nr; k++) {
              dr[k] = (D3D12_DESCRIPTOR_RANGE){r1[k].RangeType, r1[k].NumDescriptors, r1[k].BaseShaderRegister, r1[k].RegisterSpace, r1[k].Offset};
            }
            free(r1);
          } else {
            if (hostRead(hrt, rva, dr, nr * sizeof *dr) != 0) {
              for (UINT j = 0; j <= i; j++) free(ranges_alloc[j]); return E_INVALIDARG;
            }
          }
        }
        params[i].DescriptorTable.pDescriptorRanges = dr;
      }
    }
  }
  D3D12_STATIC_SAMPLER_DESC *samps = NULL;
  if (gd.NumStaticSamplers && gd.pStaticSamplers) {
    samps = calloc(gd.NumStaticSamplers, sizeof *samps);
    if (!samps || hostRead(hrt, (uint64_t)(uintptr_t)gd.pStaticSamplers, samps, gd.NumStaticSamplers * sizeof *samps) != 0) {
      free(samps); for (UINT j = 0; j < gd.NumParameters; j++) free(ranges_alloc[j]); return E_INVALIDARG;
    }
  }
  D3D12_ROOT_SIGNATURE_DESC hd = {
    .NumParameters = gd.NumParameters,
    .pParameters = gd.NumParameters ? params : NULL,
    .NumStaticSamplers = gd.NumStaticSamplers,
    .pStaticSamplers = samps,
    .Flags = gd.Flags & 0xFFFu,
  };
  void *blob = NULL;
  size_t blen = 0;
  HRESULT hr = gfxSerializeRootSignature(&hd, &blob, &blen);
  free(samps);
  for (UINT j = 0; j < gd.NumParameters; j++) free(ranges_alloc[j]);
  if (XN_FAILED(hr) || !blob || !blen) { free(blob); return XN_FAILED(hr) ? hr : E_FAIL; }

  uint64_t gbuf = hostMalloc(hrt, blen);
  if (!gbuf || hostWrite(hrt, gbuf, blob, blen) != 0) { free(blob); return E_OUTOFMEMORY; }
  free(blob);

  XnGuestBlob *gb = calloc(1, sizeof *gb);
  if (!gb) return E_OUTOFMEMORY;
  gb->guest_va = gbuf;
  gb->bytes = blen;
  atomic_store(&gb->refs, 1);
  uint64_t proxy_va = com_alloc_proxy(rt, COM_KIND_D3D_BLOB, gb, NULL);
  hostWrite(hrt, ppblob_va, &proxy_va, 8);
  return S_OK;
}

static void dyn_d3d12_serialize_rs(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                   const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  // (pRootSignature /*RCX*/, Version /*RDX*/, ppBlob /*R8*/, ppErrorBlob /*R9*/)
  if (g[CPU_R9]) { uint64_t z = 0; hostWrite(m30GlueHostRt(rt->glue), g[CPU_R9], &z, 8); }
  HRESULT hr = d3d_serialize_rs_desc_guest(rt, g[CPU_RCX], (uint32_t)g[CPU_RDX], g[CPU_R8]);
  g[CPU_RAX] = (uint64_t)(uint32_t)hr;
}

static void dyn_d3d12_serialize_versioned_rs(XnRuntime *rt, cpu_ctx *ctx, uint64_t caller,
                                             const char *dll, const char *name, uint32_t ord) {
  (void)caller; (void)dll; (void)name; (void)ord;
  uint64_t *g = cpu_ctx_gpr(ctx);
  // (pRootSignature /*RCX*/, ppBlob /*RDX*/, ppErrorBlob /*R8*/)
  if (g[CPU_R8]) { uint64_t z = 0; hostWrite(m30GlueHostRt(rt->glue), g[CPU_R8], &z, 8); }
  uint32_t ver = 1;
  if (g[CPU_RCX]) hostRead(m30GlueHostRt(rt->glue), g[CPU_RCX], &ver, 4);
  HRESULT hr = d3d_serialize_rs_desc_guest(rt, g[CPU_RCX] ? g[CPU_RCX] + 8ull : 0, ver, g[CPU_RDX]);
  if (XN_FAILED(hr)) rt_log("D3D12SerializeVersionedRootSignature(ver=%u) -> 0x%08x", ver, (unsigned)hr);
  g[CPU_RAX] = (uint64_t)(uint32_t)hr;
}
