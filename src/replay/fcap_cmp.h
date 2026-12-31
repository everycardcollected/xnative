// fcap_cmp.h: compares the output hashes of two replay runs, with the unstable.txt allowlist, live anchor check and replay/exec log
// scanner. Pure C11, no Metal. Whatever cannot be checked fails.
#ifndef XNATIVE_FCAP_CMP_H
#define XNATIVE_FCAP_CMP_H

#include <stddef.h>
#include <stdint.h>
#include "fcap.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  FCAP_OUT_COLOR    = 1,
  FCAP_OUT_DEPTH    = 2,
  FCAP_OUT_TEX_UAV  = 3,
  FCAP_OUT_BUF      = 4,
  FCAP_OUT_INDIRECT = 5,
  FCAP_OUT_PRESENT  = 6,
  FCAP_OUT_LABEL    = 7,
} FcapOutKind;

const char *fcapOutKindName(FcapOutKind k);
int fcapOutKindParse(const char *s, FcapOutKind *out);

typedef enum {
  FCAP_OUT_OK        = 1,
  FCAP_OUT_UNCHECKED = 2,
} FcapOutStatus;

const char *fcapOutStatusName(FcapOutStatus s);
int fcapOutStatusParse(const char *s, FcapOutStatus *out);

typedef struct {
  FcapOpId op_id;
  FcapOutKind kind;
  char resource[64];
  char sub[64];
  FcapOutStatus status;
  uint64_t bytes;
  FcapHash sha256;
  char label[128];
} FcapOutRec;

typedef struct {
  char fingerprint[64];
  uint32_t device_error;
  uint32_t not_idle;
  uint32_t descriptor_faults;
  uint32_t dropped_ops;
  uint32_t unsupported_records;
  uint32_t unknown_objects;
} FcapRunMeta;

typedef struct {
  FcapRunMeta meta;
  FcapOutRec *recs;
  size_t count;
  size_t cap;
} FcapRun;

void fcapRunInit(FcapRun *run);
void fcapRunFree(FcapRun *run);
FcapStatus fcapRunAppend(FcapRun *run, const FcapOutRec *rec, FcapErr *err);

// Writes and strictly parses hashes.tsv (version=1).
FcapStatus fcapRunWriteTsv(const char *path, const FcapRun *run, FcapErr *err);
FcapStatus fcapRunParseTsv(const char *text, size_t len, FcapRun *out, FcapErr *err);
FcapStatus fcapRunReadTsv(const char *path, FcapRun *out, FcapErr *err);

// Explicit allowlist (unstable.txt): every entry names an exact output key, tolerance, and reason.
// Wildcards are forbidden. The sole per-op set token is `resource = dirty_pages` (strictly requires
// kind=buf, sub=page, tolerance=ignore), covering only runtime OK 64 KiB dirty_page records for
// that exact op_id (e.g. GPU atomic pool allocators whose touched 64 KiB page set varies per run).
typedef enum {
  FCAP_TOL_IGNORE    = 1, // allow hash difference for known nondeterministic output
  FCAP_TOL_UNCHECKED = 2, // allow unchecked status when NOT a regression from ok
} FcapTolerance;

typedef struct {
  FcapOpId op_id;
  FcapOutKind kind;
  char resource[64];
  char sub[64];
  FcapTolerance tolerance;
  char reason[128];
} FcapUnstableEntry;

typedef struct {
  FcapUnstableEntry *entries;
  size_t count;
  size_t cap;
} FcapUnstableList;

void fcapUnstableInit(FcapUnstableList *list);
void fcapUnstableFree(FcapUnstableList *list);
FcapStatus fcapUnstableParse(const char *text, size_t len, FcapUnstableList *out, FcapErr *err);
FcapStatus fcapUnstableReadFile(const char *path, FcapUnstableList *out, FcapErr *err);

typedef enum {
  FCAP_CMP_PASS = 0,
  FCAP_CMP_RUNTIME_ERROR,
  FCAP_CMP_SYNTAX,
  FCAP_CMP_MISSING_ID,
  FCAP_CMP_EXTRA_ID,
  FCAP_CMP_COUNT_MISMATCH,
  FCAP_CMP_REORDERED_ID,
  FCAP_CMP_COVERAGE_REGRESSION,
  FCAP_CMP_UNCHECKED_WRITE,
  FCAP_CMP_SIZE_MISMATCH,
  FCAP_CMP_HASH_MISMATCH,
  FCAP_CMP_ANCHOR_MISMATCH,
  FCAP_CMP_LOG_ERROR,
} FcapCmpReason;

const char *fcapCmpReasonName(FcapCmpReason r);

enum {
  // For overlapped --perf replay: allow cross-queue interleaving while still failing on
  // any intra-queue reordering. Default (0) enforces both per-queue and total order.
  FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER = 1u << 0,
};

typedef struct {
  FcapCmpReason reason; // FCAP_CMP_PASS (0) iff passed; non-zero => fail closed (rc=1)
  int has_first_op_id;
  FcapOpId first_op_id;
  uint32_t checked_count;
  uint32_t waived_count;
  uint32_t diff_count;
  uint32_t missing_count;
  uint32_t extra_count;
  uint32_t unchecked_count;
  uint32_t reordered_count;
  uint32_t size_mismatch_count;
  uint32_t coverage_reg_count;
  char detail[512];
} FcapCmpReport;

// Compare candidate run against reference run. Documented MSAA unsupported coverage ("msaa_initial_contents_unsupported",
// "msaa_samples_gt_1") is allowed when both reference and candidate record matching UNCHECKED texture entries; reference OK -> UNCHECKED
// always fails FCAP_CMP_COVERAGE_REGRESSION, and non-MSAA unchecked entries fail FCAP_CMP_UNCHECKED_WRITE unless explicitly listed in
// unstable.txt. Returns FCAP_CMP_PASS (0) iff all checks pass; sets *out_report.
FcapCmpReason fcapCompareRuns(const FcapRun *ref, const FcapRun *cand,
                              const FcapUnstableList *unstable, uint32_t flags,
                              FcapCmpReport *out_report);

// Convenience wrapper: read ref TSV, cand TSV, optional unstable.txt (may be NULL), and compare.
FcapCmpReason fcapCompareFiles(const char *ref_tsv, const char *cand_tsv,
                               const char *unstable_path, uint32_t flags,
                               FcapCmpReport *out_report);

// Canonical key mapping between live FcapAnchorRec and FcapOutRec.
void fcapAnchorToOutKey(const FcapAnchorRec *a, FcapOutKind *out_kind,
                        char out_resource[64], char out_sub[64]);

// Verify live capture anchors against a replay run's output hashes. All non-listed live anchors require bit-exact SHA-256 matches. An
// anchor explicitly listed in `unstable` with exact (op_id, kind, resource, sub), tolerance=ignore, and non-empty reason waives only the
// hash comparison while still requiring exact presence, status=ok, exact byte size, and zero runtime/device errors.
FcapCmpReason fcapCheckAnchors(const FcapAnchorRec *anchors, size_t nanchors,
                               const FcapRun *run, const FcapUnstableList *unstable,
                               FcapCmpReport *out_report);

// Scan a replay/exec text log for GPU errors, device-lost faults, NOT IDLE, dead executor,
// unmapped conversions, nonzero descriptor faults / unknown objects / missing pipelines.
FcapCmpReason fcapScanLog(const char *log_text, size_t len, FcapCmpReport *out_report);
FcapCmpReason fcapScanLogFile(const char *path, FcapCmpReport *out_report);

#ifdef __cplusplus
}
#endif
#endif
