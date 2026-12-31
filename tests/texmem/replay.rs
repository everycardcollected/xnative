//! A recorded game (xnrec, include/xn_mc2rec.h, recorded with XNATIVE_MC2_GAME=1) as a script.
//!
//! From the recording: which textures and views exist, which views a descriptor scan found, page-map edits, copies and
//! clears by address, CPU and DirectStorage writes, submits and their ends. Not recorded, so made up here:
//! * contents: every write gets its own value,
//! * which views a draw samples: `picks` named views per submit, from the seed,
//! * writes no fault saw, and buffer writes by shaders.
//! Not played though recorded: when the executor reached an item (ITEM_RUN); a ticket starts and ends at its TICKET_END.
//!
//! CPU and disk writes name a physical page, which may be mapped nowhere at that moment (streaming fills a page first and
//! maps it afterwards). Each such page gets one address of its own, `window`, and is written there.
//! `World` is its own oracle, so a wrong guess here makes the script less like the game, never the verdict wrong.
//!
//! One texture in `one_in` is kept, chosen by its serial, with all that touches its addresses. Textures the title may
//! render to or write as UAV are left out: this is an ro script. An array slice counts as a texture of its own.
use crate::contract::*;
use crate::events::Ev;
use crate::fuzz::Rng;
use std::collections::{BTreeMap, BTreeSet, HashMap};

/// Numbers of include/xn_mc2rec.h, each with its C name: replay_rec.rs compares them with what the C compiler says.
macro_rules! layout {
    ($($m:ident: $t:ty { $($name:ident = $v:expr, $c:literal;)* })*) => {
        $(mod $m { $(pub const $name: $t = $v;)* })*
        #[allow(dead_code)]
        pub const LAYOUT: &[(&str, u64)] = &[$($(($c, $v)),*),*];
    };
}
layout! {
    ty: u16 {
        ITEM = 2, "XNREC_ITEM"; SUBMIT_OPS = 3, "XNREC_SUBMIT_OPS"; TICKET_END = 6, "XNREC_TICKET_END";
        TWIN_CREATE = 7, "XNREC_TWIN_CREATE"; TWIN_JOIN = 8, "XNREC_TWIN_JOIN"; FAULT = 12, "XNREC_FAULT";
        DS_WRITE = 18, "XNREC_DS_WRITE"; DROP = 21, "XNREC_DROP"; FOOTER = 23, "XNREC_FOOTER";
        TICKET_ITEMS = 26, "XNREC_TICKET_ITEMS"; MEP = 41, "XNREC_MAP_EDIT_PAGES";
        RES = 44, "XNREC_RES"; VIEW = 45, "XNREC_VIEW"; SCAN = 46, "XNREC_SCAN";
    }
    op: u8 {
        TARGET = 1, "XNREC_O_TARGET"; PASS = 2, "XNREC_O_PASS"; DISPATCH = 3, "XNREC_O_DISPATCH";
        COPY_TEX = 4, "XNREC_O_COPY_TEX"; COPY_RAW = 5, "XNREC_O_COPY_RAW"; CLEAR_TEX = 6, "XNREC_O_CLEAR_TEX";
        CLEAR_RAW = 7, "XNREC_O_CLEAR_RAW"; LABEL = 8, "XNREC_O_LABEL"; MAP = 9, "XNREC_O_MAP";
        RESOLVE = 10, "XNREC_O_RESOLVE"; BUILD_AS = 11, "XNREC_O_BUILD_AS"; COPY_AS = 12, "XNREC_O_COPY_AS";
        WRITES = 2, "XNREC_F_W";
    }
    val: u32 {
        VERSION = 4, "XNREC_VERSION"; HF_GAME = 512, "XNREC_HF_GAME"; K_SUBMIT = 0, "XNREC_K_SUBMIT"; MEM_W = 2, "MEM_W";
        MEP_LAST = 1 << 31, "XNREC_MEP_LAST"; TI_OVERFLOW = 1 << 31, "XNREC_TI_FLAG_OVERFLOW";
        SCAN_LAST = 1, "XNREC_SCF_LAST"; SCAN_EXACT = 2, "XNREC_SCF_EXACT"; SCAN_GONE = 1 << 31, "XNREC_SCE_GONE";
    }
    at: usize {
        FILE_VERSION = 8, "XnrecFileHeader.version"; FILE_HEAD = 12, "XnrecFileHeader.header_bytes"; FILE_FLAGS = 40, "XnrecFileHeader.flags";
        FILE = 64, "sizeof XnrecFileHeader";
        HDR_TYPE = 0, "XnrecHdr.type"; HDR_LEN = 2, "XnrecHdr.len"; HDR_TID = 4, "XnrecHdr.tid"; HDR = 16, "sizeof XnrecHdr";
        RES_VA = 0, "XnrecRes.va"; RES_SERIAL = 16, "XnrecRes.serial"; RES_SLICES = 44, "XnrecRes.slices"; RES_FLAGS = 52, "XnrecRes.flags";
        RES_NMIP = 60, "XnrecRes.nmip"; RES_STRIDE = 64, "XnrecRes.slice_stride"; RES_MIPS = 72, "sizeof XnrecRes";
        MIP_OFF = 0, "XnrecResMip.off"; MIP_BYTES = 8, "XnrecResMip.bytes"; MIP = 16, "sizeof XnrecResMip";
        VIEW_SERIAL = 0, "XnrecView.serial"; VIEW_ROW = 16, "XnrecView.row"; VIEW_GEN = 20, "XnrecView.gen"; VIEW_FORMAT = 24, "XnrecView.format";
        VIEW_LEVEL = 28, "XnrecView.level"; VIEW_LEVELS = 30, "XnrecView.levels"; VIEW_SLICE = 32, "XnrecView.slice"; VIEW_SLICES = 34, "XnrecView.slices";
        SCAN_N = 8, "XnrecScanHdr.n"; SCAN_FLAGS = 12, "XnrecScanHdr.flags"; SCAN_ENTS = 16, "sizeof XnrecScanHdr";
        ENT_ROW = 0, "XnrecScanEnt.row"; ENT_GEN = 4, "XnrecScanEnt.gen"; ENT = 8, "sizeof XnrecScanEnt";
        ITEM_ARRIVAL = 0, "XnrecItem.arrival"; ITEM_NUMBER = 8, "XnrecItem.a"; ITEM_TOK = 32, "XnrecItem.tok";
        ITEM_QUEUE = 40, "XnrecItem.queue"; ITEM_KIND = 44, "XnrecItem.kind";
        OPS_TOK = 0, "XnrecOpsHdr.tok"; OPS = 16, "sizeof XnrecOpsHdr";
        OP_A = 0, "XnrecOperand.a"; OP_B = 8, "XnrecOperand.b"; OP_CLS = 20, "XnrecOperand.cls"; OP_FLAGS = 21, "XnrecOperand.flags";
        OP_X = 22, "XnrecOperand.x"; OP_Y = 24, "XnrecOperand.y"; OP_Z = 26, "XnrecOperand.z"; OP = 32, "sizeof XnrecOperand";
        END_TICKET = 0, "XnrecTicket.ticket";
        TI_TICKET = 0, "XnrecTiHdr.ticket"; TI_N = 12, "XnrecTiHdr.n"; TI_ITEMS = 16, "sizeof XnrecTiHdr";
        MEP_VA = 0, "XnrecMepHdr.va"; MEP_NUMBER = 16, "XnrecMepHdr.number"; MEP_QUEUE = 24, "XnrecMepHdr.queue"; MEP_N = 28, "XnrecMepHdr.n";
        MEP_PAGES = 32, "sizeof XnrecMepHdr";
        TWIN_VA = 0, "XnrecTwin.va"; TWIN_HANDLE = 44, "XnrecTwin.handle";
        JOIN_VA = 0, "XnrecJoin.va"; JOIN_HANDLE = 12, "XnrecJoin.handle"; JOIN_RC = 22, "XnrecJoin.rc";
        FAULT_PAGE = 40, "XnrecFault.page"; FAULT_PART = 44, "XnrecFault.part"; FAULT_ACCESS = 48, "XnrecFault.access"; FAULT_RET = 72, "XnrecFault.ret";
        DS_VA = 0, "XnrecDsWrite.va"; DS_BYTES = 8, "XnrecDsWrite.bytes"; DS_ACCESS = 16, "XnrecDsWrite.access";
        DS_PHYS = 24, "XnrecDsWrite.phys"; DS_OK = 28, "XnrecDsWrite.ok";
    }
}
const NO_PAGE: u32 = u32::MAX;

fn u16_at(b: &[u8], o: usize) -> u16 { u16::from_le_bytes(b[o..o + 2].try_into().unwrap()) }
fn u32_at(b: &[u8], o: usize) -> u32 { u32::from_le_bytes(b[o..o + 4].try_into().unwrap()) }
fn u64_at(b: &[u8], o: usize) -> u64 { u64::from_le_bytes(b[o..o + 8].try_into().unwrap()) }

struct Rec<'a> { ty: u16, tid: u32, p: &'a [u8] }
/// Every record; refuses a file that is incomplete, because a lost record would look like a bug in the system under test.
fn records(b: &[u8]) -> Result<Vec<Rec<'_>>, String> {
    if b.len() < at::FILE || &b[..8] != b"XNMC2TR\0" { return Err("not an xnrec file".into()); }
    let (version, head, flags) = (u32_at(b, at::FILE_VERSION), u32_at(b, at::FILE_HEAD) as usize, u32_at(b, at::FILE_FLAGS));
    if version != val::VERSION { return Err(format!("version {version}, expected {}", val::VERSION)); }
    if flags & val::HF_GAME == 0 { return Err("recorded without XNATIVE_MC2_GAME".into()); }
    let (mut pos, mut out, mut done) = (head, Vec::new(), false);
    while pos + at::HDR <= b.len() && !done {
        let (ty, len, tid) = (u16_at(b, pos + at::HDR_TYPE), usize::from(u16_at(b, pos + at::HDR_LEN)), u32_at(b, pos + at::HDR_TID));
        let Some(p) = b.get(pos + at::HDR..pos + at::HDR + len) else { break };
        if ty == ty::DROP { return Err(format!("records were dropped (at byte {pos})")); }
        done = ty == ty::FOOTER;
        out.push(Rec { ty, tid, p });
        pos += at::HDR + len;
    }
    if done { Ok(out) } else { Err(format!("no footer: the recording did not stop cleanly (ends at byte {pos})")) }
}

/// A recorded texture: per slice, its address and mips.
struct Res { va: u64, mips: Vec<(u64, u64)>, stride: u64, slices: u32, keep: bool }
impl Res {
    fn slice_va(&self, s: u32) -> u64 { self.va + u64::from(s) * self.stride }
}
/// The address, far from the title's, where the script writes to a physical page.
pub fn window(page: Page) -> u64 { (1 << 60) + u64::from(page) * PAGE }
/// A DirectStorage bracket as its begin record names it (the end record has no access and, for a page, no size).
struct Bracket { va: u64, bytes: u64, phys: bool, write: bool }
/// mem's number of the page a physical DS_WRITE names. The record holds the title's page number, which counts 4 KiB from
/// 64 KiB on (ds_phys_page_begin, src/app/xnative_run.m).
fn title_page(va: u64) -> Option<Page> {
    let pfn = va >> 32;
    if pfn % 16 == 0 { ((pfn >> 4) as u32).checked_sub(1) } else { None }
}
#[allow(dead_code)]   // printed
#[derive(Default, Debug)]
pub struct Counts {
    pub records: usize, pub textures: usize, pub kept: usize, pub views: usize, pub views_unknown: usize, pub scans: usize,
    pub submits: usize, pub map_edits: usize, pub items_unended: usize,
    /// CPU and disk writes played; to a page no kept texture ever has; to an address without a page.
    pub writes: usize, pub writes_elsewhere: usize, pub writes_unmapped: usize,
    /// Disk writes that ended, by address and by page; begun, but refused by mem.
    pub disk_va: usize, pub disk_page: usize, pub disk_refused: usize,
}

struct Conv {
    rng: Rng,
    one_in: u64,
    res: HashMap<u64, Res>,
    /// Pages of kept textures.
    pages: BTreeSet<u64>,
    /// The page table as of the last submit.
    map: BTreeMap<u64, Page>,
    /// Physical pages that back a kept texture at any time in the recording, and those that have their window.
    backing: BTreeSet<Page>,
    windows: BTreeSet<Page>,
    /// The disk write each thread is in.
    open: HashMap<u32, Bracket>,
    /// (row, gen) -> one slot per slice, with the words.
    rows: HashMap<(u32, u32), Vec<(Slot, View)>>,
    gen_of: HashMap<u32, u32>,
    in_heap: BTreeSet<(u32, u32)>,
    found: BTreeSet<(u32, u32)>,
    /// Rows created since the last scan ended: that scan's successor may have run before they existed.
    young: BTreeSet<(u32, u32)>,
    slots: Slot,
    val: u32,
    evs: Vec<Ev>,
    n: Counts,
}

impl Conv {
    fn val(&mut self) -> u32 { self.val += 1; self.val }

    fn resource(&mut self, p: &[u8]) {
        let (va, serial) = (u64_at(p, at::RES_VA), u64_at(p, at::RES_SERIAL));
        let (slices, flags, nmip) = (u32_at(p, at::RES_SLICES), u32_at(p, at::RES_FLAGS), u32_at(p, at::RES_NMIP) as usize);
        let stride = u64_at(p, at::RES_STRIDE);
        self.n.textures += 1;
        // Out to whole cells; the address itself is aligned far beyond a cell.
        let mips: Vec<(u64, u64)> = (0..nmip).map(|i| {
            let m = at::RES_MIPS + i * at::MIP;
            let (o, b) = (u64_at(p, m + at::MIP_OFF), u64_at(p, m + at::MIP_BYTES));
            let lo = o / CELL * CELL;
            (lo, (o + b).div_ceil(CELL) * CELL - lo)
        }).collect();
        let keep = flags & 7 == 0 && !mips.is_empty() && va % CELL == 0 && stride % CELL == 0
            && Rng::new(serial).below(self.one_in) == 0;
        let r = Res { va, mips, stride, slices: slices.max(1), keep };
        if keep {
            self.n.kept += 1;
            for s in 0..r.slices {
                for m in &r.mips {
                    let lo = r.slice_va(s) + m.0;
                    self.pages.extend((lo / PAGE..=(lo + m.1 - 1) / PAGE).map(|p| p * PAGE));
                }
            }
        }
        self.res.insert(serial, r);
    }

    fn view(&mut self, p: &[u8]) {
        let (serial, row, gen_, format) = (u64_at(p, at::VIEW_SERIAL), u32_at(p, at::VIEW_ROW), u32_at(p, at::VIEW_GEN), u32_at(p, at::VIEW_FORMAT));
        let (level, levels, slice, slices) = (u16_at(p, at::VIEW_LEVEL), u16_at(p, at::VIEW_LEVELS), u16_at(p, at::VIEW_SLICE), u16_at(p, at::VIEW_SLICES));
        if let Some(old) = self.gen_of.insert(row, gen_) { self.drop_row((row, old)); self.rows.remove(&(row, old)); }
        let Some(r) = self.res.get(&serial) else { self.n.views_unknown += 1; return };
        let (first, last) = (u32::from(level), (u32::from(level) + u32::from(levels)).min(r.mips.len() as u32));
        if !r.keep || first >= last { return; }
        let mut out = Vec::new();
        for s in u32::from(slice)..(u32::from(slice) + u32::from(slices.max(1))).min(r.slices) {
            out.push((self.slots, View { va: r.slice_va(s), format, mips: r.mips.clone(), first, count: last - first }));
            self.slots += 1;
        }
        self.n.views += 1;
        for (slot, view) in &out { self.evs.push(Ev::Desc { slot: *slot, view: view.clone() }); }
        self.rows.insert((row, gen_), out);
        self.in_heap.insert((row, gen_));
        self.young.insert((row, gen_));
    }
    fn drop_row(&mut self, k: (u32, u32)) {
        self.young.remove(&k);
        if !self.in_heap.remove(&k) { return; }
        for (slot, _) in &self.rows[&k] { self.evs.push(Ev::Clear { slot: *slot }); }
    }

    fn scan(&mut self, p: &[u8]) {
        let (n, flags) = (u32_at(p, at::SCAN_N) as usize, u32_at(p, at::SCAN_FLAGS));
        for i in 0..n {
            let e = at::SCAN_ENTS + i * at::ENT;
            let (row, gen_) = (u32_at(p, e + at::ENT_ROW), u32_at(p, e + at::ENT_GEN));
            let k = (row & !val::SCAN_GONE, gen_);
            if row & val::SCAN_GONE != 0 { self.found.remove(&k); self.drop_row(k); continue; }
            self.found.insert(k);
            // Words that came back without a call.
            if self.rows.contains_key(&k) && self.in_heap.insert(k) {
                for (slot, view) in &self.rows[&k] { self.evs.push(Ev::Words { dst: *slot, view: view.clone() }); }
            }
        }
        if flags & val::SCAN_LAST == 0 { return; }
        // Created, but in no heap at the scan after the next one either.
        if flags & val::SCAN_EXACT != 0 {
            let lost: Vec<_> = self.in_heap.iter().filter(|k| !self.found.contains(k) && !self.young.contains(k)).copied().collect();
            for k in lost { self.drop_row(k); }
        }
        self.young.clear();
        self.n.scans += 1;
        self.evs.push(Ev::Advance);
    }

    /// The runs of kept pages in [va, va + bytes), out to whole cells.
    fn kept(&self, va: u64, bytes: u64) -> Vec<(u64, u64)> {
        let mut out: Vec<(u64, u64)> = Vec::new();
        if bytes == 0 { return out; }
        let (lo, hi) = (va / CELL * CELL, va.saturating_add(bytes).div_ceil(CELL) * CELL);
        for &p in self.pages.range(lo / PAGE * PAGE..hi) {
            let (a, b) = (p.max(lo), (p + PAGE).min(hi));
            match out.last_mut() { Some(x) if x.0 + x.1 == a => x.1 += b - a, _ => out.push((a, b - a)) }
        }
        out
    }
    /// A write by the CPU or DirectStorage to a physical page, mapped or not.
    fn page_write(&mut self, page: Page, off: u64, bytes: u64) {
        let (lo, hi) = (off / CELL * CELL, (off + bytes).min(PAGE).div_ceil(CELL) * CELL);
        if bytes == 0 || lo >= hi { return; }
        if !self.backing.contains(&page) { self.n.writes_elsewhere += 1; return; }
        self.n.writes += 1;
        let (va, val) = (window(page), self.val());
        if self.windows.insert(page) { self.evs.push(Ev::Map { va, pages: vec![Some(page)] }); }
        self.evs.push(Ev::Write { va: va + lo, bytes: hi - lo, val });
    }
    fn va_write(&mut self, va: u64, bytes: u64) {
        for (a, n) in self.kept(va, bytes) {
            for p in (a / PAGE..=(a + n - 1) / PAGE).map(|p| p * PAGE) {
                let (lo, hi) = (a.max(p), (a + n).min(p + PAGE));
                if let Some(&page) = self.map.get(&p) { self.page_write(page, lo - p, hi - lo); } else { self.n.writes_unmapped += 1; }
            }
        }
    }
    /// The bytes are there when the bracket ends; what was written, only its begin says. A begin without an end was refused.
    fn disk(&mut self, tid: u32, p: &[u8]) -> Result<(), String> {
        let (va, bytes, phys) = (u64_at(p, at::DS_VA), u64_at(p, at::DS_BYTES), u32_at(p, at::DS_PHYS) != 0);
        if u32_at(p, at::DS_OK) == 1 {
            let write = u64_at(p, at::DS_ACCESS) & u64::from(val::MEM_W) != 0;
            if self.open.insert(tid, Bracket { va, bytes, phys, write }).is_some_and(|b| b.write) { self.n.disk_refused += 1; }
            return Ok(());
        }
        let b = self.open.remove(&tid).filter(|b| b.phys == phys && if phys { b.va >> 32 == va >> 32 } else { (b.va, b.bytes) == (va, bytes) })
            .ok_or_else(|| format!("thread {tid} ends a DirectStorage access to {va:#x} that it did not begin"))?;
        if !b.write { return Ok(()); }
        if phys {
            let page = title_page(b.va).ok_or_else(|| format!("a DirectStorage write to page number {:#x}", b.va >> 32))?;
            self.n.disk_page += 1;
            self.page_write(page, b.va & 0xffff_ffff, b.bytes);
        } else {
            self.n.disk_va += 1;
            self.va_write(b.va, b.bytes);
        }
        Ok(())
    }
    fn samples(&mut self, picks: usize, ops: &mut Vec<GpuOp>) {
        let named: Vec<(u32, u32)> = self.in_heap.iter().copied().collect();
        if named.is_empty() { return; }
        for _ in 0..picks {
            let slots = &self.rows[self.rng.pick(&named)];
            if slots.is_empty() { continue; }
            let (slot, first, count) = { let (s, v) = &slots[self.rng.below(slots.len() as u64) as usize]; (*s, v.first, v.count) };
            ops.push(GpuOp::Sample { slot, mip: first + self.rng.below(u64::from(count)) as u32 });
        }
    }
}

/// `picks`: views sampled per submit that draws or dispatches.
pub fn convert(file: &[u8], seed: u64, one_in: u64, picks: usize) -> Result<(Vec<Ev>, Counts), String> {
    let recs = records(file)?;
    // Ahead of time: the pages of every edit by (queue, submit number), and the ticket every item ends with.
    let mut edits: HashMap<(u32, u64), BTreeMap<u64, u32>> = HashMap::new();
    let mut ticket_of: HashMap<u64, u64> = HashMap::new();
    for r in &recs {
        if r.ty == ty::MEP {
            let (va, number, queue, n) = (u64_at(r.p, at::MEP_VA), u64_at(r.p, at::MEP_NUMBER), u32_at(r.p, at::MEP_QUEUE), u32_at(r.p, at::MEP_N) & !val::MEP_LAST);
            let e = edits.entry((queue, number)).or_default();
            for i in 0..n as usize { e.insert(va + i as u64 * PAGE, u32_at(r.p, at::MEP_PAGES + i * 4)); }
        } else if r.ty == ty::TICKET_ITEMS {
            let (t, n) = (u64_at(r.p, at::TI_TICKET), u32_at(r.p, at::TI_N));
            if n & val::TI_OVERFLOW != 0 { return Err(format!("ticket {t}: its item list overflowed")); }
            for i in 0..n as usize { ticket_of.insert(u64_at(r.p, at::TI_ITEMS + i * 8), t); }
        }
    }
    let mut c = Conv {
        rng: Rng::new(seed), one_in, res: HashMap::new(), pages: BTreeSet::new(), map: BTreeMap::new(),
        backing: BTreeSet::new(), windows: BTreeSet::new(), open: HashMap::new(),
        rows: HashMap::new(), gen_of: HashMap::new(), in_heap: BTreeSet::new(), found: BTreeSet::new(), young: BTreeSet::new(),
        slots: 0, val: 0, evs: Vec::new(), n: Counts { records: recs.len(), ..Default::default() },
    };
    // Which pages matter must be known before the first map edit.
    for r in &recs { if r.ty == ty::RES { c.resource(r.p); } }
    c.backing = edits.values().flatten().filter(|(va, to)| **to != NO_PAGE && c.pages.contains(va)).map(|(_, to)| *to).collect();
    let mut ops: HashMap<u64, Vec<&[u8]>> = HashMap::new();
    let mut handles: HashMap<u32, u64> = HashMap::new();   // Metal handle -> address
    let mut by_va: HashMap<u64, u64> = HashMap::new();     // address -> serial of the newest kept texture there
    let mut queue: std::collections::VecDeque<u64> = Default::default();   // arrivals of the submits not ended
    let mut ended: BTreeSet<u64> = BTreeSet::new();
    for r in &recs {
        let p = r.p;
        match r.ty {
            ty::RES => { by_va.insert(u64_at(p, at::RES_VA), u64_at(p, at::RES_SERIAL)); }
            ty::VIEW => c.view(p),
            ty::SCAN => c.scan(p),
            ty::TWIN_CREATE => { handles.insert(u32_at(p, at::TWIN_HANDLE), u64_at(p, at::TWIN_VA)); }
            ty::TWIN_JOIN => if p[at::JOIN_RC] == 0 { handles.insert(u32_at(p, at::JOIN_HANDLE), u64_at(p, at::JOIN_VA)); },
            ty::SUBMIT_OPS => ops.entry(u64_at(p, at::OPS_TOK)).or_default().extend(p[at::OPS..].chunks_exact(at::OP)),
            ty::FAULT => if u32_at(p, at::FAULT_ACCESS) & val::MEM_W != 0 && u32_at(p, at::FAULT_RET) != 0 {
                c.page_write(u32_at(p, at::FAULT_PAGE), u64::from(u32_at(p, at::FAULT_PART)) * PART, PART);
            },
            ty::DS_WRITE => c.disk(r.tid, p)?,
            ty::ITEM if u32_at(p, at::ITEM_KIND) == val::K_SUBMIT => {
                let (arrival, number) = (u64_at(p, at::ITEM_ARRIVAL), u64_at(p, at::ITEM_NUMBER));
                let (tok, q) = (u64_at(p, at::ITEM_TOK), u32_at(p, at::ITEM_QUEUE));
                let mut edit = edits.remove(&(q, number)).unwrap_or_default();
                let mut out: Vec<GpuOp> = Vec::new();
                let mut draws = false;
                for o in ops.remove(&tok).unwrap_or_default() {
                    let (a, b, x, w) = (u64_at(o, at::OP_A), u64_at(o, at::OP_B), u16_at(o, at::OP_X), o[at::OP_FLAGS] & op::WRITES != 0);
                    let write = match o[at::OP_CLS] {
                        op::PASS | op::DISPATCH => { draws = true; continue }
                        op::COPY_RAW | op::CLEAR_RAW if w => Some((a, b)),
                        // The sizes the engine takes for these (gfx_queue.c, texInvalidateRawRange).
                        op::LABEL => Some((a, u64::from(x))),
                        op::RESOLVE => Some((a, b * 8)),
                        op::BUILD_AS | op::COPY_AS => Some((a, PAGE)),
                        // The stencil plane has its own place, which no record gives.
                        op::TARGET if u16_at(o, at::OP_Z) == 2 => None,
                        // Drawn, copied or cleared into a texture: its mip's guest bytes change, and with them a kept
                        // texture's in the same memory.
                        op::TARGET | op::COPY_TEX | op::CLEAR_TEX if w => handles.get(&(a as u32)).and_then(|va| by_va.get(va)).and_then(|s| c.res.get(s)).and_then(|t| {
                            let m = t.mips.get(usize::from(x))?;
                            Some((t.slice_va(u32::from(u16_at(o, at::OP_Y))) + m.0, m.1))
                        }),
                        op::MAP => {
                            for v in (0..b).map(|i| a + i * PAGE) {
                                let Some(to) = edit.remove(&v) else { continue };
                                if !c.pages.contains(&v) { continue; }
                                let to = (to != NO_PAGE).then_some(to);
                                match to { Some(p) => { c.map.insert(v, p); } None => { c.map.remove(&v); } }
                                c.n.map_edits += 1;
                                match out.last_mut() {
                                    Some(GpuOp::Map { va, pages }) if *va + pages.len() as u64 * PAGE == v => pages.push(to),
                                    _ => out.push(GpuOp::Map { va: v, pages: vec![to] }),
                                }
                            }
                            None
                        }
                        _ => None,
                    };
                    if let Some((va, bytes)) = write {
                        for (va, bytes) in c.kept(va, bytes) { let val = c.val(); out.push(GpuOp::WriteRaw { va, bytes, val }); }
                    }
                }
                if draws { c.samples(picks, &mut out); }
                if out.is_empty() { continue; }
                c.n.submits += 1;
                c.evs.push(Ev::Submit { ops: out });
                queue.push_back(arrival);
            }
            // The scripts have one queue, so a ticket that ends early waits for the ones before it.
            ty::TICKET_END => {
                ended.insert(u64_at(p, at::END_TICKET));
                while queue.front().is_some_and(|a| ticket_of.get(a).is_some_and(|t| ended.contains(t))) {
                    queue.pop_front();
                    c.evs.push(Ev::End);
                }
            }
            _ => {}
        }
    }
    c.n.items_unended = queue.len();
    c.n.disk_refused += c.open.values().filter(|b| b.write).count();
    Ok((c.evs, c.n))
}

// a small recording made by hand
#[derive(Default)]
struct File(Vec<u8>);
impl File {
    fn new(flags: u32) -> File {
        let mut b = b"XNMC2TR\0".to_vec();
        for x in [val::VERSION, 64, 0, 0, 0, 0, 0, 0, flags] { b.extend(x.to_le_bytes()); }
        b.resize(64, 0);
        File(b)
    }
    fn rec(&mut self, ty: u16, words: &[u32]) { self.rec_by(0, ty, words); }
    fn rec_by(&mut self, tid: u32, ty: u16, words: &[u32]) {
        self.0.extend(ty.to_le_bytes());
        self.0.extend((words.len() as u16 * 4).to_le_bytes());
        self.0.extend(tid.to_le_bytes());
        self.0.extend([0; 8]);
        for w in words { self.0.extend(w.to_le_bytes()); }
    }
}
/// Reads a file whose content is known, and refuses damaged ones. Returns what is wrong.
pub fn self_test() -> Result<(), String> {
    let (lo, hi) = (0u32, 6u32);   // address 0x6_0000_0000
    let make = |drop: bool, footer: bool, stray_end: bool| {
        let mut f = File::new(val::HF_GAME);
        // va, bytes, serial, format, w, h, d, levels, slices, samples, flags, mode, nmip, stride, mips
        f.rec(ty::RES, &[lo, hi, 0x20000, 0, 7, 0, 28, 512, 256, 1, 2, 1, 1, 0, 0, 2, 0, 0, 0, 0, 0x10000, 0, 0x10000, 0, 0x4000, 0]);
        f.rec(ty::VIEW, &[7, 0, lo, hi, 5, 1, 28, 2 << 16, 1 << 16, 0]);
        f.rec(ty::SCAN, &[1, 0, 1, 3, 5, 1]);
        // token 9: map two pages, then draw
        let map = [lo, hi, 2, 0, 0, 9, 0, 0];
        let draw = [0, 0, 1, 0, 1, 2, 0, 0];
        f.rec(ty::SUBMIT_OPS, &[&[9, 0, 0, 2][..], &map, &draw].concat());
        f.rec(ty::ITEM, &[1, 0, 1, 0, 2, 0, 0, 0, 9, 0, 0, 0, 0, 0]);
        f.rec(ty::MEP, &[lo, hi, 1, 0, 1, 0, 0, 2 | 1 << 31, 40, 41]);
        f.rec(ty::TICKET_ITEMS, &[1, 0, 0, 1, 1, 0]);
        f.rec(ty::TICKET_END, &[1, 0, 0, 0]);
        if drop { f.rec(ty::DROP, &[0; 16]); }
        // a CPU store to page 41, part 0
        let mut fault = [0u32; 20];
        (fault[10], fault[11], fault[12], fault[18]) = (41, 0, 2, 1);
        f.rec(ty::FAULT, &fault);
        (fault[10], fault[18]) = (40, 0);   // refused: nothing was written
        f.rec(ty::FAULT, &fault);
        // Disk writes. The end has access 0, and for a page 0 bytes too: that is how the recorder writes them.
        let (at_va, at_page) = (|a: u32, ok: u32| [lo + 0x10180, hi, 0x300, 0, if ok == 1 { a } else { 0 }, 0, 0, ok],
                                |page: u32, off: u32, bytes: u32, ok: u32| [off, (page + 1) << 4, bytes, 0, if ok == 1 { 2 } else { 0 }, 0, 1, ok]);
        // By address, while another thread reads there.
        f.rec_by(1, ty::DS_WRITE, &at_va(2, 1));
        f.rec_by(2, ty::DS_WRITE, &at_va(1, 1));
        f.rec_by(2, ty::DS_WRITE, &at_va(1, 2));
        f.rec_by(1, ty::DS_WRITE, &at_va(2, 2));
        // By page: one that is mapped, one that is mapped later, one of no texture; and one that mem refused.
        for (page, off, bytes) in [(40, 0x8000, 0x1000), (42, 0, 0x10000), (99, 0, 0x10000)] {
            f.rec_by(1, ty::DS_WRITE, &at_page(page, off, bytes, 1));
            f.rec_by(1, ty::DS_WRITE, &at_page(page, 0, 0, 2));
        }
        f.rec_by(1, ty::DS_WRITE, &at_page(40, 0, 0x100, 1));
        if stray_end { f.rec_by(3, ty::DS_WRITE, &at_va(2, 2)); }
        // token 10: map page 42 in, write a label of 8 bytes and 64 query results
        let label = [lo + 0x204, hi, 7, 0, 1, 8 | 2 << 8 | 8 << 16, 0, 0];
        let resolve = [lo + 0x1000, hi, 64, 0, 2, 10 | 2 << 8, 0, 0];
        f.rec(ty::SUBMIT_OPS, &[&[10, 0, 0, 3][..], &[lo, hi, 1, 0, 0, 9, 0, 0], &label, &resolve].concat());
        f.rec(ty::ITEM, &[2, 0, 2, 0, 3, 0, 0, 0, 10, 0, 0, 0, 0, 0]);
        f.rec(ty::MEP, &[lo, hi, 2, 0, 2, 0, 0, 1 | 1 << 31, 42]);
        f.rec(ty::TICKET_ITEMS, &[2, 0, 0, 1, 2, 0]);
        f.rec(ty::TICKET_END, &[2, 0, 0, 0]);
        f.rec(ty::SCAN, &[2, 0, 1, 3, 5 | 1 << 31, 1]);
        if footer { f.rec(ty::FOOTER, &[0; 16]); }
        f.0
    };
    let (evs, n) = convert(&make(false, true, false), 1, 1, 1)?;
    let got: Vec<String> = evs.iter().map(|e| e.to_string()).collect();
    let want = ["desc 0 600000000 f28 0+10000,10000+4000 mips 0..2", "advance", "submit map 600000000 pages 40 41; sample 0.",
                "end", "map 1000000000290000 pages 41", "write 1000000000290000+4000 = 1", "write 1000000000290100+400 = 2",
                "map 1000000000280000 pages 40", "write 1000000000288000+1000 = 3",
                "map 10000000002a0000 pages 42", "write 10000000002a0000+10000 = 4",
                "submit map 600000000 pages 42; rawwrite 600000200+100 = 5; rawwrite 600001000+200 = 6", "end", "clear 0", "advance"];
    if got.len() != want.len() || !got.iter().zip(want).all(|(g, w)| g.starts_with(w)) { return Err(format!("read as {got:#?}\n{n:?}")); }
    if (n.disk_va, n.disk_page, n.disk_refused, n.writes, n.writes_elsewhere) != (1, 3, 1, 4, 1) { return Err(format!("counted as {n:?}")); }
    if convert(&make(false, true, true), 1, 1, 1).is_ok() { return Err("accepts the end of a disk write that never began".into()); }
    if convert(&make(true, true, false), 1, 1, 1).is_ok() { return Err("accepts a file with dropped records".into()); }
    if convert(&make(false, false, false), 1, 1, 1).is_ok() { return Err("accepts a file without a footer".into()); }
    if convert(&File::new(0).0, 1, 1, 1).is_ok() { return Err("accepts a file without game records".into()); }
    Ok(())
}
