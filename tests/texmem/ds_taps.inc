// Writes DirectStorage records in the form of existing recordings, for test_rec.c.
static void rec_ds_write(uint64_t va, uint64_t bytes, uint32_t phys, uint32_t ok, uint32_t access) {
  XnrecDsWrite r = {va, bytes, access, phys, ok};
  xnrecEmit(XNREC_DS_WRITE, &r, sizeof r);
}
static void *ds_mem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if (xnrecOn()) rec_ds_write(va, bytes, 0, 1, access);
  return memHostBegin(rt->mem, va, bytes, access, bad);
}
static void ds_mem_end(void *ctx, uint64_t va, uint64_t bytes) {
  XnRuntime *rt = (XnRuntime *)ctx;
  memHostEnd(rt->mem, va, bytes);
  if (xnrecOn()) rec_ds_write(va, bytes, 0, 2, 0);
}
static void *ds_phys_page_begin(void *ctx, uint64_t pfn, uint32_t offset, uint32_t bytes) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if ((pfn & 0xfull) != 0ull) return NULL;
  uint64_t idx = pfn >> 4;
  if (idx == 0ull || idx > (uint64_t)MEM_NONE) return NULL;
  uint32_t pg = (uint32_t)(idx - 1ull);
  if (xnrecOn()) rec_ds_write(pfn << 32 | offset, bytes, 1, 1, MEM_W);
  return memPageHostBegin(rt->mem, pg, offset, bytes);
}
static void ds_phys_page_end(void *ctx, uint64_t pfn) {
  XnRuntime *rt = (XnRuntime *)ctx;
  if ((pfn & 0xfull) != 0ull) return;
  uint64_t idx = pfn >> 4;
  if (idx == 0ull || idx > (uint64_t)MEM_NONE) return;
  uint32_t pg = (uint32_t)(idx - 1ull);
  memPageHostEnd(rt->mem, pg);
  if (xnrecOn()) rec_ds_write(pfn << 32, 0, 1, 2, 0);
}
