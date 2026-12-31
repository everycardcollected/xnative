// Plays a StormTrace through the real src/gfx, src/tex/tex_store.c and src/exec/exec.c with seeded completion times and checks what must always hold.
#include "storm_runner.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  MAX_VA_SLOTS = 256,
  MAX_OBJS     = 256,
  MAX_QUEUES   = 16,
};

typedef struct {
  int live;
  uint64_t va;
  uint32_t pages;
} VaSlot;

typedef struct {
  StormMockEnv *env;
  ID3D12Device2 *dev;
  ID3D12RootSignature *rs;
  ID3D12PipelineState *cs_pso;
  ID3D12CommandQueue *queues[MAX_QUEUES];
  uint32_t nqueues;

  VaSlot vas[MAX_VA_SLOTS];
  ID3D12Heap *heaps[MAX_OBJS];
  ID3D12DescriptorHeap *dheaps[MAX_OBJS];
  uint32_t dheap_type[MAX_OBJS];
  uint32_t dheap_count[MAX_OBJS];
  ID3D12Resource *res[MAX_OBJS];
  ID3D12Fence *fences[MAX_OBJS];

  // Allocators and lists are used again only after their submission has completed.
  ID3D12CommandAllocator **allocs;
  ID3D12GraphicsCommandList6 **lists;
  uint32_t nlists, cap_lists;
} RunnerState;

static void fail_msg(StormRunReport *rep, const char *msg) {
  if (rep->fail_reason[0] == '\0') {
    snprintf(rep->fail_reason, sizeof rep->fail_reason, "%s", msg);
  }
}

static int ensure_queue(RunnerState *st, uint32_t q) {
  if (q >= st->nqueues || q >= MAX_QUEUES) return 0;
  if (st->queues[q]) return 1;
  D3D12_COMMAND_QUEUE_DESC qd;
  memset(&qd, 0, sizeof qd);
  qd.Type = (q == 0) ? D3D12_COMMAND_LIST_TYPE_DIRECT
          : (q == 2) ? D3D12_COMMAND_LIST_TYPE_COPY
                     : D3D12_COMMAND_LIST_TYPE_COMPUTE;
  void *out = NULL;
  if (st->dev->v->CreateCommandQueue(st->dev, &qd, &IID_ID3D12CommandQueue, &out) != S_OK || !out) return 0;
  st->queues[q] = (ID3D12CommandQueue *)out;
  return 1;
}

static int init_pipeline(RunnerState *st) {
  D3D12_DESCRIPTOR_RANGE range = {0, 64, 0, 0, 0}; // SRV t0..t63
  D3D12_ROOT_PARAMETER params[2];
  memset(params, 0, sizeof params);
  params[0].ParameterType = 0; // DESCRIPTOR_TABLE
  params[0].DescriptorTable.NumDescriptorRanges = 1;
  params[0].DescriptorTable.pDescriptorRanges = &range;
  params[0].ShaderVisibility = 0; // All
  params[1].ParameterType = 1; // 32BIT_CONSTANTS
  params[1].Constants.ShaderRegister = 0;
  params[1].Constants.RegisterSpace = 0;
  params[1].Constants.Num32BitValues = 1;
  params[1].ShaderVisibility = 0; // All

  D3D12_ROOT_SIGNATURE_DESC rsd;
  memset(&rsd, 0, sizeof rsd);
  rsd.NumParameters = 2;
  rsd.pParameters = params;

  void *rs_blob = NULL;
  size_t rs_len = 0;
  if (gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len) != S_OK) return 0;
  void *rs_out = NULL;
  HRESULT hr = st->dev->v->CreateRootSignature(st->dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rs_out);
  free(rs_blob);
  if (hr != S_OK || !rs_out) return 0;
  st->rs = (ID3D12RootSignature *)rs_out;

  size_t cs_len = 0;
  uint8_t *cs_blob = stormMakeShaderBlob(1, SHADER_STAGE_COMPUTE, 2, &cs_len);
  if (!cs_blob) return 0;
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd;
  memset(&cpd, 0, sizeof cpd);
  cpd.pRootSignature = st->rs;
  cpd.CS.pShaderBytecode = cs_blob;
  cpd.CS.BytecodeLength = cs_len;
  void *pso_out = NULL;
  hr = st->dev->v->CreateComputePipelineState(st->dev, &cpd, &IID_ID3D12PipelineState, &pso_out);
  free(cs_blob);
  if (hr != S_OK || !pso_out) return 0;
  st->cs_pso = (ID3D12PipelineState *)pso_out;
  return 1;
}

static int track_list(RunnerState *st, ID3D12CommandAllocator *al, ID3D12GraphicsCommandList6 *cl) {
  if (st->nlists == st->cap_lists) {
    uint32_t ncap = st->cap_lists ? st->cap_lists * 2u : 64u;
    ID3D12CommandAllocator **na = realloc(st->allocs, (size_t)ncap * sizeof *na);
    if (!na) return 0;
    st->allocs = na;
    ID3D12GraphicsCommandList6 **nl = realloc(st->lists, (size_t)ncap * sizeof *nl);
    if (!nl) return 0;
    st->lists = nl;
    st->cap_lists = ncap;
  }
  st->allocs[st->nlists] = al;
  st->lists[st->nlists] = cl;
  st->nlists++;
  return 1;
}

static D3D12_CPU_DESCRIPTOR_HANDLE dheap_cpu_at(RunnerState *st, uint32_t hid, uint32_t slot) {
  D3D12_CPU_DESCRIPTOR_HANDLE h = {0};
  if (hid >= MAX_OBJS || !st->dheaps[hid]) return h;
  st->dheaps[hid]->v->GetCPUDescriptorHandleForHeapStart(st->dheaps[hid], &h);
  uint32_t inc = st->dev->v->GetDescriptorHandleIncrementSize(st->dev, st->dheap_type[hid]);
  h.ptr += (uint64_t)slot * inc;
  return h;
}

static D3D12_GPU_DESCRIPTOR_HANDLE dheap_gpu_at(RunnerState *st, uint32_t hid, uint32_t slot) {
  D3D12_GPU_DESCRIPTOR_HANDLE h = {0};
  if (hid >= MAX_OBJS || !st->dheaps[hid]) return h;
  st->dheaps[hid]->v->GetGPUDescriptorHandleForHeapStart(st->dheaps[hid], &h);
  uint32_t inc = st->dev->v->GetDescriptorHandleIncrementSize(st->dev, st->dheap_type[hid]);
  h.ptr += (uint64_t)slot * inc;
  return h;
}

static void cleanup_objects(RunnerState *st) {
  for (uint32_t i = 0; i < st->nlists; i++) {
    if (st->lists[i]) st->lists[i]->v->Release(st->lists[i]);
    if (st->allocs[i]) st->allocs[i]->v->Release(st->allocs[i]);
  }
  free(st->lists); st->lists = NULL;
  free(st->allocs); st->allocs = NULL;
  st->nlists = st->cap_lists = 0;

  for (uint32_t i = 0; i < MAX_OBJS; i++) {
    if (st->dheaps[i]) { st->dheaps[i]->v->Release(st->dheaps[i]); st->dheaps[i] = NULL; }
    if (st->res[i])    { st->res[i]->v->Release(st->res[i]);       st->res[i] = NULL; }
    if (st->heaps[i])  { st->heaps[i]->v->Release(st->heaps[i]);   st->heaps[i] = NULL; }
    if (st->fences[i]) { st->fences[i]->v->Release(st->fences[i]); st->fences[i] = NULL; }
  }
  if (st->cs_pso) { st->cs_pso->v->Release(st->cs_pso); st->cs_pso = NULL; }
  if (st->rs)     { st->rs->v->Release(st->rs);         st->rs = NULL; }
  for (uint32_t q = 0; q < MAX_QUEUES; q++) {
    if (st->queues[q]) { st->queues[q]->v->Release(st->queues[q]); st->queues[q] = NULL; }
  }
  for (uint32_t i = 0; i < MAX_VA_SLOTS; i++) {
    if (st->vas[i].live) {
      stormMockFreeVaSlot(st->env, st->vas[i].va, st->vas[i].pages);
      st->vas[i].live = 0;
    }
  }
}

int stormRunTrace(const StormTrace *tr, const StormRunOpts *opts, StormRunReport *out) {
  if (!tr || !opts || !out) return 0;
  memset(out, 0, sizeof *out);

  uint32_t drain_ms = opts->drain_timeout_ms ? opts->drain_timeout_ms : 3000u;

  StormMockConfig mc;
  memset(&mc, 0, sizeof mc);
  mc.queues = tr->hdr.queues ? tr->hdr.queues : 4u;
  mc.view_rows = tr->hdr.view_rows ? tr->hdr.view_rows : 256u;
  mc.sampler_rows = tr->hdr.sampler_rows ? tr->hdr.sampler_rows : 256u;
  mc.hw_queues = 2;
  mc.sched = opts->sched;
  mc.max_lag = opts->max_lag;
  mc.rng_seed = opts->rng_seed;
  mc.expect_exec_fault = opts->expect_exec_fault;

  StormMockEnv *env = stormMockCreate(&mc);
  if (!env) {
    fail_msg(out, "stormMockCreate failed");
    return 0;
  }

  RunnerState st;
  memset(&st, 0, sizeof st);
  st.env = env;
  st.dev = stormMockDevice(env);
  st.nqueues = mc.queues;

  if (!init_pipeline(&st)) {
    fail_msg(out, "init_pipeline failed");
    cleanup_objects(&st);
    stormMockDestroy(env);
    return 0;
  }
  for (uint32_t q = 0; q < st.nqueues; q++) {
    if (!ensure_queue(&st, q)) {
      fail_msg(out, "CreateCommandQueue failed");
      cleanup_objects(&st);
      stormMockDestroy(env);
      return 0;
    }
  }

  int batch_open = 0;
  uint64_t last_token = 0;

  for (size_t i = 0; i < tr->nops; i++) {
    const StormOp *op = &tr->ops[i];
    out->ops_executed++;

    switch (op->kind) {
      case STORM_OP_VA_RESERVE: {
        if (op->va_slot >= MAX_VA_SLOTS) { fail_msg(out, "va_slot out of range"); goto done_loop; }
        if (st.vas[op->va_slot].live) {
          stormMockFreeVaSlot(env, st.vas[op->va_slot].va, st.vas[op->va_slot].pages);
          st.vas[op->va_slot].live = 0;
        }
        uint64_t va = 0;
        if (!stormMockAllocVaSlot(env, op->width, op->flags ? 1 : 0, &va)) {
          fail_msg(out, "stormMockAllocVaSlot failed");
          goto done_loop;
        }
        st.vas[op->va_slot] = (VaSlot){1, va, op->width};
        break;
      }
      case STORM_OP_VA_FREE: {
        if (op->va_slot < MAX_VA_SLOTS && st.vas[op->va_slot].live) {
          stormMockFreeVaSlot(env, st.vas[op->va_slot].va, st.vas[op->va_slot].pages);
          st.vas[op->va_slot].live = 0;
        }
        break;
      }
      case STORM_OP_HEAP_CREATE: {
        if (op->id >= MAX_OBJS) { fail_msg(out, "heap id out of range"); goto done_loop; }
        if (st.heaps[op->id]) { st.heaps[op->id]->v->Release(st.heaps[op->id]); st.heaps[op->id] = NULL; }
        D3D12_HEAP_DESC hd;
        memset(&hd, 0, sizeof hd);
        hd.SizeInBytes = (uint64_t)(op->width ? op->width : 1u) * MEM_PAGE;
        hd.Properties.Type = op->sub_kind ? op->sub_kind : D3D12_HEAP_TYPE_DEFAULT;
        hd.Alignment = MEM_PAGE;
        void *hout = NULL;
        if (st.dev->v->CreateHeap(st.dev, &hd, &IID_ID3D12Heap, &hout) != S_OK || !hout) {
          fail_msg(out, "CreateHeap failed");
          goto done_loop;
        }
        st.heaps[op->id] = (ID3D12Heap *)hout;
        break;
      }
      case STORM_OP_HEAP_RELEASE: {
        if (op->id < MAX_OBJS && st.heaps[op->id]) {
          st.heaps[op->id]->v->Release(st.heaps[op->id]);
          st.heaps[op->id] = NULL;
        }
        break;
      }
      case STORM_OP_DHEAP_CREATE: {
        if (op->id >= MAX_OBJS) { fail_msg(out, "dheap id out of range"); goto done_loop; }
        if (st.dheaps[op->id]) { st.dheaps[op->id]->v->Release(st.dheaps[op->id]); st.dheaps[op->id] = NULL; }
        D3D12_DESCRIPTOR_HEAP_DESC dd;
        memset(&dd, 0, sizeof dd);
        dd.Type = op->sub_kind;
        dd.NumDescriptors = op->width ? op->width : 16u;
        dd.Flags = op->flags ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : 0u;
        void *dout = NULL;
        if (st.dev->v->CreateDescriptorHeap(st.dev, &dd, &IID_ID3D12DescriptorHeap, &dout) != S_OK || !dout) {
          fail_msg(out, "CreateDescriptorHeap failed");
          goto done_loop;
        }
        st.dheaps[op->id] = (ID3D12DescriptorHeap *)dout;
        st.dheap_type[op->id] = dd.Type;
        st.dheap_count[op->id] = dd.NumDescriptors;
        break;
      }
      case STORM_OP_DHEAP_RELEASE: {
        if (op->id < MAX_OBJS && st.dheaps[op->id]) {
          st.dheaps[op->id]->v->Release(st.dheaps[op->id]);
          st.dheaps[op->id] = NULL;
        }
        break;
      }
      case STORM_OP_RES_CREATE: {
        if (op->id >= MAX_OBJS) { fail_msg(out, "res id out of range"); goto done_loop; }
        if (st.res[op->id]) { st.res[op->id]->v->Release(st.res[op->id]); st.res[op->id] = NULL; }
        D3D12_RESOURCE_DESC rd;
        memset(&rd, 0, sizeof rd);
        void *rout = NULL;
        HRESULT hr = E_FAIL;
        if (op->sub_kind == STORM_RES_COMMITTED_BUF) {
          rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
          rd.Width = op->width ? op->width : 4096u;
          rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
          rd.SampleDesc.Count = 1; rd.Layout = 1; rd.Flags = op->flags;
          D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 0, 0};
          hr = st.dev->v->CreateCommittedResource(st.dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &rout);
        } else if (op->sub_kind == STORM_RES_COMMITTED_TEX) {
          rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
          rd.Width = op->width ? op->width : 64u;
          rd.Height = op->height ? op->height : 64u;
          rd.DepthOrArraySize = 1;
          rd.MipLevels = (uint16_t)(op->mips ? op->mips : 1u);
          rd.Format = op->dxgi_fmt ? op->dxgi_fmt : 28u;
          rd.SampleDesc.Count = 1; rd.Layout = 0; rd.Flags = op->flags;
          D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT, 0, 0, 0, 0};
          hr = st.dev->v->CreateCommittedResource(st.dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &rout);
        } else if (op->sub_kind == STORM_RES_PLACED_TEX) {
          if (op->va_slot >= MAX_VA_SLOTS || !st.vas[op->va_slot].live) {
            fail_msg(out, "placed tex references unallocated va_slot");
            goto done_loop;
          }
          rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
          rd.Width = op->width ? op->width : 64u;
          rd.Height = op->height ? op->height : 64u;
          rd.DepthOrArraySize = 1;
          rd.MipLevels = (uint16_t)(op->mips ? op->mips : 1u);
          rd.Format = op->dxgi_fmt ? op->dxgi_fmt : 28u;
          rd.SampleDesc.Count = 1; rd.Layout = 0; rd.Flags = op->flags;
          if ((uint64_t)op->va_off >= (uint64_t)st.vas[op->va_slot].pages * MEM_PAGE) {
            fail_msg(out, "res_create va_off out of va_slot bounds");
            goto done_loop;
          }
          uint64_t va = st.vas[op->va_slot].va + op->va_off;
          hr = gfxCreatePlacedResourceAtVa(st.dev, va, &rd, 0, NULL, &IID_ID3D12Resource, &rout);
        }
        if (hr != S_OK || !rout) {
          fail_msg(out, "resource create failed");
          goto done_loop;
        }
        st.res[op->id] = (ID3D12Resource *)rout;
        break;
      }
      case STORM_OP_RES_RELEASE: {
        if (op->id < MAX_OBJS && st.res[op->id]) {
          st.res[op->id]->v->Release(st.res[op->id]);
          st.res[op->id] = NULL;
        }
        break;
      }
      case STORM_OP_RES_REVIVE: {
        if (op->id < MAX_OBJS && st.res[op->id]) {
          gfxResourceRevive(st.res[op->id]);
        }
        break;
      }
      case STORM_OP_VIEW_CREATE: {
        if (op->id >= MAX_OBJS || !st.dheaps[op->id] || op->id2 >= MAX_OBJS || !st.res[op->id2] ||
            op->height >= st.dheap_count[op->id]) {
          fail_msg(out, "view_create invalid heap/res id or slot out of range");
          goto done_loop;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = dheap_cpu_at(&st, op->id, op->height);
        uint32_t fmt = op->dxgi_fmt ? op->dxgi_fmt : 28u;
        if (op->sub_kind == STORM_VIEW_SRV) {
          D3D12_SHADER_RESOURCE_VIEW_DESC sd;
          memset(&sd, 0, sizeof sd);
          sd.Format = fmt;
          sd.ViewDimension = 4; // TEXTURE2D
          sd.Shader4ComponentMapping = 0x1688u; // D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
          sd.Texture2D.MipLevels = 1;
          st.dev->v->CreateShaderResourceView(st.dev, st.res[op->id2], &sd, cpu);
        } else if (op->sub_kind == STORM_VIEW_UAV) {
          D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
          memset(&ud, 0, sizeof ud);
          ud.Format = fmt;
          ud.ViewDimension = 4; // TEXTURE2D
          st.dev->v->CreateUnorderedAccessView(st.dev, st.res[op->id2], NULL, &ud, cpu);
        } else if (op->sub_kind == STORM_VIEW_RTV) {
          D3D12_RENDER_TARGET_VIEW_DESC rvd;
          memset(&rvd, 0, sizeof rvd);
          rvd.Format = fmt;
          rvd.ViewDimension = 4; // TEXTURE2D
          st.dev->v->CreateRenderTargetView(st.dev, st.res[op->id2], &rvd, cpu);
        }
        break;
      }
      case STORM_OP_DESC_COPY: {
        uint32_t cnt = op->width ? op->width : 1u;
        if (op->id >= MAX_OBJS || !st.dheaps[op->id] || op->id2 >= MAX_OBJS || !st.dheaps[op->id2] ||
            st.dheap_type[op->id] != st.dheap_type[op->id2] ||
            op->height >= st.dheap_count[op->id] || cnt > st.dheap_count[op->id] - op->height ||
            op->dxgi_fmt >= st.dheap_count[op->id2] || cnt > st.dheap_count[op->id2] - op->dxgi_fmt) {
          fail_msg(out, "desc_copy invalid heap id or slot range");
          goto done_loop;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE dst = dheap_cpu_at(&st, op->id, op->height);
        D3D12_CPU_DESCRIPTOR_HANDLE src = dheap_cpu_at(&st, op->id2, op->dxgi_fmt);
        // Publishing a read-only image can wait for a previous upload. With
        // simulated GPU lag the producer cannot also advance the completion
        // queue during that wait. Use the same ticker as blocking Presents.
        if (mc.max_lag) stormMockStartAsyncTicker(env, 250u);
        st.dev->v->CopyDescriptorsSimple(st.dev, cnt, dst, src, st.dheap_type[op->id]);
        if (mc.max_lag) stormMockStopAsyncTicker(env);
        break;
      }
      case STORM_OP_MAP_PAGES: {
        if (op->va_slot >= MAX_VA_SLOTS || !st.vas[op->va_slot].live) {
          fail_msg(out, "map_pages invalid va_slot");
          goto done_loop;
        }
        uint32_t np = op->width ? op->width : 1u;
        if (op->va_off > st.vas[op->va_slot].pages || np > st.vas[op->va_slot].pages - op->va_off) {
          fail_msg(out, "map_pages page range exceeds va_slot");
          goto done_loop;
        }
        uint32_t *pages = calloc(np, sizeof(uint32_t));
        if (!pages) { fail_msg(out, "oom map_pages"); goto done_loop; }
        uint64_t map_va = st.vas[op->va_slot].va + (uint64_t)op->va_off * MEM_PAGE;
        for (uint32_t k = 0; k < np; k++) {
          if (op->sub_kind) {
            pages[k] = MEM_NONE;
          } else {
            uint32_t pg = memPageAt(stormMockMem(env), map_va + (uint64_t)k * MEM_PAGE);
            pages[k] = (pg != MEM_NONE) ? pg : (op->height + k);
          }
        }
        ExecMap em = {.va = map_va, .first_page = 0, .pages = np};
        HRESULT hr = gfxQueueMapPages(st.queues[op->queue], &em, 1, pages, np, NULL, NULL);
        free(pages);
        if (hr != S_OK) {
          fail_msg(out, "gfxQueueMapPages failed");
          goto done_loop;
        }
        break;
      }
      case STORM_OP_SUBMIT: {
        if (op->flags & 1u) {
          stormMockArmFailNextTicket(env, 1);
        }
        uint32_t ltype = (op->queue == 0) ? D3D12_COMMAND_LIST_TYPE_DIRECT
                       : (op->queue == 2) ? D3D12_COMMAND_LIST_TYPE_COPY
                                          : D3D12_COMMAND_LIST_TYPE_COMPUTE;
        void *al_out = NULL, *cl_out = NULL;
        if (st.dev->v->CreateCommandAllocator(st.dev, ltype, &IID_ID3D12CommandAllocator, &al_out) != S_OK || !al_out) {
          fail_msg(out, "CreateCommandAllocator failed");
          goto done_loop;
        }
        if (st.dev->v->CreateCommandList(st.dev, 0, ltype, al_out, NULL, &IID_ID3D12GraphicsCommandList6, &cl_out) != S_OK || !cl_out) {
          ((ID3D12CommandAllocator *)al_out)->v->Release(al_out);
          fail_msg(out, "CreateCommandList failed");
          goto done_loop;
        }
        ID3D12CommandAllocator *al = (ID3D12CommandAllocator *)al_out;
        ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)cl_out;
        if (!track_list(&st, al, cl)) {
          cl->v->Release(cl);
          al->v->Release(al);
          fail_msg(out, "oom track_list");
          goto done_loop;
        }

        if (ltype != D3D12_COMMAND_LIST_TYPE_COPY) {
          if (op->id < MAX_OBJS && st.dheaps[op->id]) {
            void *heaps_arr[1] = {st.dheaps[op->id]};
            cl->v->SetDescriptorHeaps(cl, 1, heaps_arr);
          }
          cl->v->SetComputeRootSignature(cl, st.rs);
          cl->v->SetPipelineState(cl, st.cs_pso);
          if (op->id < MAX_OBJS && st.dheaps[op->id] && op->mips > 0) {
            if (op->dxgi_fmt >= st.dheap_count[op->id] || op->mips > st.dheap_count[op->id] - op->dxgi_fmt) {
              fail_msg(out, "submit root_slot range exceeds descriptor heap");
              goto done_loop;
            }
            D3D12_GPU_DESCRIPTOR_HANDLE gh = dheap_gpu_at(&st, op->id, op->dxgi_fmt);
            if (gh.ptr) {
              cl->v->SetComputeRootDescriptorTable(cl, 0, gh);
              cl->v->SetComputeRoot32BitConstant(cl, 1, op->mips, 0);
            }
          } else {
            cl->v->SetComputeRoot32BitConstant(cl, 1, 0, 0);
          }
          uint32_t nops = op->width ? op->width : 1u;
          for (uint32_t k = 0; k < nops; k++) {
            cl->v->Dispatch(cl, 1, 1, 1);
          }
        }
        if (op->aux_slot > 0) {
          if (op->aux_slot >= MAX_VA_SLOTS || !st.vas[op->aux_slot].live ||
              (uint64_t)op->aux_off + 8ull > (uint64_t)st.vas[op->aux_slot].pages * MEM_PAGE) {
            fail_msg(out, "submit label_va_slot or label_off out of bounds");
            goto done_loop;
          }
          uint64_t lva = st.vas[op->aux_slot].va + op->aux_off;
          if (gfxListWriteLabel(cl, lva, 8, op->value) != S_OK) {
            fail_msg(out, "gfxListWriteLabel failed");
            goto done_loop;
          }
        }
        if (cl->v->Close(cl) != S_OK) {
          fail_msg(out, "CommandList::Close failed");
          goto done_loop;
        }
        void *arr[1] = {cl};
        st.queues[op->queue]->v->ExecuteCommandLists(st.queues[op->queue], 1, arr);
        break;
      }
      case STORM_OP_FENCE_CREATE: {
        if (op->id >= MAX_OBJS) { fail_msg(out, "fence id out of range"); goto done_loop; }
        if (st.fences[op->id]) { st.fences[op->id]->v->Release(st.fences[op->id]); st.fences[op->id] = NULL; }
        void *fout = NULL;
        if (st.dev->v->CreateFence(st.dev, op->value, 0, &IID_ID3D12Fence, &fout) != S_OK || !fout) {
          fail_msg(out, "CreateFence failed");
          goto done_loop;
        }
        st.fences[op->id] = (ID3D12Fence *)fout;
        break;
      }
      case STORM_OP_FENCE_RELEASE: {
        if (op->id < MAX_OBJS && st.fences[op->id]) {
          st.fences[op->id]->v->Release(st.fences[op->id]);
          st.fences[op->id] = NULL;
        }
        break;
      }
      case STORM_OP_FENCE_SIGNAL_GPU: {
        if (op->id >= MAX_OBJS || !st.fences[op->id]) { fail_msg(out, "fence_signal_gpu bad id"); goto done_loop; }
        (void)st.queues[op->queue]->v->Signal(st.queues[op->queue], st.fences[op->id], op->value);
        break;
      }
      case STORM_OP_FENCE_SIGNAL_CPU: {
        if (op->id >= MAX_OBJS || !st.fences[op->id]) { fail_msg(out, "fence_signal_cpu bad id"); goto done_loop; }
        (void)st.fences[op->id]->v->Signal(st.fences[op->id], op->value);
        break;
      }
      case STORM_OP_FENCE_WAIT_GPU: {
        if (op->id >= MAX_OBJS || !st.fences[op->id]) { fail_msg(out, "fence_wait_gpu bad id"); goto done_loop; }
        (void)st.queues[op->queue]->v->Wait(st.queues[op->queue], st.fences[op->id], op->value);
        break;
      }
      case STORM_OP_LABEL_WRITE_GPU: {
        if (op->va_slot >= MAX_VA_SLOTS || !st.vas[op->va_slot].live ||
            (uint64_t)op->va_off + (uint64_t)op->width > (uint64_t)st.vas[op->va_slot].pages * MEM_PAGE) {
          fail_msg(out, "label_write_gpu invalid va_slot or offset");
          goto done_loop;
        }
        uint64_t lva = st.vas[op->va_slot].va + op->va_off;
        if (gfxQueueWriteLabel(st.queues[op->queue], lva, op->width, op->value) != S_OK) {
          fail_msg(out, "gfxQueueWriteLabel failed");
          goto done_loop;
        }
        break;
      }
      case STORM_OP_LABEL_WAIT_GPU: {
        if (op->va_slot >= MAX_VA_SLOTS || !st.vas[op->va_slot].live ||
            (uint64_t)op->va_off + (uint64_t)op->width > (uint64_t)st.vas[op->va_slot].pages * MEM_PAGE) {
          fail_msg(out, "label_wait_gpu invalid va_slot or offset");
          goto done_loop;
        }
        uint64_t lva = st.vas[op->va_slot].va + op->va_off;
        if (gfxQueueWaitLabel(st.queues[op->queue], lva, op->width, ~0ull, (ExecCmp)op->dxgi_fmt, op->value) != S_OK) {
          fail_msg(out, "gfxQueueWaitLabel failed");
          goto done_loop;
        }
        break;
      }
      case STORM_OP_BATCH_BEGIN: {
        execBatchBegin(stormMockExec(env));
        batch_open++;
        break;
      }
      case STORM_OP_BATCH_END: {
        if (batch_open > 0) {
          execBatchEnd(stormMockExec(env));
          batch_open--;
        }
        break;
      }
      case STORM_OP_PRESENT: {
        if (op->id >= MAX_OBJS || !st.res[op->id]) { fail_msg(out, "present bad res_id"); goto done_loop; }
        ExecHandle th = gfxResourceTex(st.res[op->id], NULL, NULL, NULL);
        uint64_t tok = op->value ? op->value : last_token;
        int pr = stormPacerPresent(env, op->queue, th, tok, op->flags);
        if (pr < 0) {
          out->timed_out = 1;
          fail_msg(out, "present stalled or executor dead");
          goto done_loop;
        }
        break;
      }
      case STORM_OP_FRAME_PACE_WAIT: {
        if (op->value > 0xFFFFFFFFull) {
          fail_msg(out, "frame_pace_wait timeout_ms exceeds uint32");
          goto done_loop;
        }
        if (op->height != 0u && op->height != STORM_FIXED_MAX_IN_FLIGHT) {
          fail_msg(out, "frame_pace_wait max_in_flight must be 0 or fixed N=2");
          goto done_loop;
        }
        uint64_t tok = (op->sub_kind == GFX_FRAME_EVENT_DISPLAY_FLIP) ? last_token : 0ull;
        int tok_written = 0;
        HRESULT hr = stormPacerWaitEvent(env, op->sub_kind, (uint32_t)op->value, op->flags, &tok, &tok_written);
        if (hr != S_OK && hr != S_FALSE) {
          out->timed_out = 1;
          fail_msg(out, "frame_pace_wait stalled or executor dead");
          goto done_loop;
        }
        if (op->sub_kind == GFX_FRAME_EVENT_ORIGIN && tok_written && tok) {
          last_token = tok;
        }
        break;
      }
      case STORM_OP_DRAIN: {
        if (!stormMockWaitIdleTimeoutMs(env, drain_ms)) {
          out->timed_out = 1;
          fail_msg(out, "drain timed out (queue stalled / deadlock)");
          goto done_loop;
        }
        break;
      }
    }
  }

done_loop:
  while (batch_open > 0) {
    execBatchEnd(stormMockExec(env));
    batch_open--;
  }

  // Drain pending GPU work with bounded timeout before releasing objects.
  if (!out->timed_out && !execIsDead(stormMockExec(env))) {
    if (!stormMockWaitIdleTimeoutMs(env, drain_ms)) {
      out->timed_out = 1;
      fail_msg(out, "final drain timed out");
    }
  }
  out->exec_dead = execIsDead(stormMockExec(env));
  stormMockGetInvariants(env, &out->inv);
  stormMockGetPacerStats(env, &out->pacer);
  out->max_exec_frame_lag = stormMockMaxExecFrameLag(env);

  // Release all of the title's objects, then check: no object, handle, row or ledger byte may be left, and no fault may come during teardown.
  cleanup_objects(&st);
  if (!out->timed_out && !execIsDead(stormMockExec(env))) {
    if (!stormMockWaitIdleTimeoutMs(env, drain_ms)) {
      out->timed_out = 1;
      fail_msg(out, "teardown drain timed out");
    }
  }
  out->exec_dead = execIsDead(stormMockExec(env));
  out->live_com_at_end = gfxLiveObjects(st.dev);
  stormMockGetInvariants(env, &out->inv_end);
  out->inv = out->inv_end;
  stormMockDestroy(env);

  // The checks on the final totals; any violation fails.
  const StormInvariants *iv = &out->inv_end;
  if (out->fail_reason[0] == '\0') {
    if (iv->dummy_bound_rows > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason, "dummy_bound_rows=%llu (> 0)",
               (unsigned long long)iv->dummy_bound_rows);
    } else if (iv->rows_retired_under_queued_work > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason, "rows_retired_under_queued_work=%llu (> 0)",
               (unsigned long long)iv->rows_retired_under_queued_work);
    } else if (iv->dead_handles > 0 || iv->dead_handle_converts > 0 || iv->alloc_young_drops > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason,
               "dead_handles=%llu dead_converts=%llu alloc_young=%llu (> 0)",
               (unsigned long long)iv->dead_handles,
               (unsigned long long)iv->dead_handle_converts,
               (unsigned long long)iv->alloc_young_drops);
    } else if (iv->exec_faults > 0 || iv->gfx_faults > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason, "exec_faults=%llu gfx_faults=%llu (> 0)",
               (unsigned long long)iv->exec_faults, (unsigned long long)iv->gfx_faults);
    } else if (!opts->allow_dead_exec && out->exec_dead) {
      snprintf(out->fail_reason, sizeof out->fail_reason, "executor died unexpectedly");
    } else if (opts->max_lag > 0 && iv->max_observed_lag > (uint64_t)opts->max_lag + 8ull) {
      snprintf(out->fail_reason, sizeof out->fail_reason, "max_observed_lag=%llu exceeded budget %u+8",
               (unsigned long long)iv->max_observed_lag, opts->max_lag);
    } else if (out->live_com_at_end > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason, "leaked COM objects at end: %u", out->live_com_at_end);
    } else if (!opts->allow_dead_exec && (iv->live_handles > 0 || iv->live_rows > 0 || iv->ledger_bytes_live > 0)) {
      snprintf(out->fail_reason, sizeof out->fail_reason,
               "leaked harness objects at end: handles=%llu rows=%llu ledger_bytes=%llu",
               (unsigned long long)iv->live_handles,
               (unsigned long long)iv->live_rows,
               (unsigned long long)iv->ledger_bytes_live);
    } else if (out->pacer.max_in_flight_limit != STORM_FIXED_MAX_IN_FLIGHT ||
               out->pacer.max_in_flight_observed > STORM_FIXED_MAX_IN_FLIGHT ||
               out->max_exec_frame_lag > STORM_FIXED_MAX_IN_FLIGHT) {
      snprintf(out->fail_reason, sizeof out->fail_reason,
               "pacer in_flight exceeded fixed N=2: limit=%u pacer_max=%u exec_max=%llu",
               out->pacer.max_in_flight_limit, out->pacer.max_in_flight_observed,
               (unsigned long long)out->max_exec_frame_lag);
    } else if (out->pacer.handoff_wedge_recoveries > 0 || out->pacer.present_wedge_recoveries > 0 ||
               out->pacer.ring_evictions > 0 || out->pacer.unimpl_total > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason,
               "pacer anomaly: ho_wedge=%llu pres_wedge=%llu evict=%llu unimpl=%llu",
               (unsigned long long)out->pacer.handoff_wedge_recoveries,
               (unsigned long long)out->pacer.present_wedge_recoveries,
               (unsigned long long)out->pacer.ring_evictions,
               (unsigned long long)out->pacer.unimpl_total);
    } else if (!opts->allow_dead_exec && out->pacer.current_in_flight > 0) {
      snprintf(out->fail_reason, sizeof out->fail_reason,
               "pacer stranded in_flight=%u at teardown", out->pacer.current_in_flight);
    }
  }
  out->passed = (out->fail_reason[0] == '\0');
  return out->passed;
}
