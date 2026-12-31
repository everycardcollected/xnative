//! A script as data, one event per line. The random generator writes them and shrinks them, and a recording becomes one. `step` skips an event the
//! game could not have made in the state it finds, so any part of a script is a script again.
use crate::contract::*;

#[derive(Clone, Debug, PartialEq)]
pub enum Ev {
    Map { va: u64, pages: Vec<Option<Page>> },
    Write { va: u64, bytes: u64, val: u32 },
    Read { va: u64, bytes: u64 },
    Desc { slot: Slot, view: View },
    Copy { dst: Slot, src: Slot },
    Memcpy { dst: Slot, src: Slot },
    Words { dst: Slot, view: View },
    Clear { slot: Slot },
    Submit { ops: Vec<GpuOp> },
    /// The oldest ticket runs to its end.
    End,
    Advance,
}

/// Play one event; false: skipped.
pub fn step(w: &mut World, e: &Ev) -> bool {
    match e {
        Ev::Map { va, pages } => {
            if w.gpu_owns(*va, pages.len() as u64 * PAGE) { return false; }
            w.map(*va, pages);
        }
        Ev::Write { va, bytes, val } => {
            if !mapped(w, *va, *bytes) || w.gpu_owns(*va, *bytes) { return false; }
            w.cpu_write(*va, *bytes, *val);
        }
        Ev::Read { va, bytes } => {
            if !mapped(w, *va, *bytes) || w.gpu_owns(*va, *bytes) { return false; }
            w.cpu_read(*va, *bytes);
        }
        Ev::Desc { slot, view } => w.write_desc(*slot, view),
        Ev::Copy { dst, src } => {
            if dst == src || !w.heap.contains_key(src) || w.unseen(*src) { return false; }
            w.copy_desc(*dst, *src);
        }
        Ev::Memcpy { dst, src } => {
            if dst == src || !w.heap.contains_key(src) { return false; }
            w.memcpy_desc(*dst, *src);
        }
        Ev::Words { dst, view } => {
            if !w.made(view) { return false; }
            w.memcpy_words(*dst, view);
        }
        Ev::Clear { slot } => {
            if !w.heap.contains_key(slot) { return false; }
            w.clear_desc(*slot);
        }
        Ev::Submit { ops } => {
            let ops: Vec<GpuOp> = ops.iter().filter(|o| match o {
                GpuOp::Sample { slot, mip } | GpuOp::Store { slot, mip, .. } => w.usable(*slot, *mip),
                _ => true,
            }).cloned().collect();
            if ops.is_empty() { return false; }
            w.submit(&ops);
        }
        Ev::End => {
            let Some(t) = w.oldest() else { return false };
            w.gpu_start(t);
            w.gpu_end(t);
        }
        Ev::Advance => { w.advance(); }
    }
    true
}
fn mapped(w: &World, va: u64, bytes: u64) -> bool {
    (va & !(PAGE - 1)..va + bytes).step_by(PAGE as usize).all(|v| w.page_at(v).is_some())
}

/// Play a script on a fresh world and end it. Returns the errors.
pub fn play(sys: Box<dyn MemSystem>, evs: &[Ev]) -> Vec<String> {
    let mut w = World::new(sys);
    for e in evs { step(&mut w, e); }
    w.finish()
}

// text
fn view(v: &View) -> String {
    let m: Vec<String> = v.mips.iter().map(|m| format!("{:x}+{:x}", m.0, m.1)).collect();
    format!("{:x} f{} {} mips {}..{}", v.va, v.format, m.join(","), v.first, v.first + v.count)
}
fn pages(p: &[Option<Page>]) -> String {
    p.iter().map(|p| p.map_or("-".into(), |p| p.to_string())).collect::<Vec<_>>().join(" ")
}
impl std::fmt::Display for Ev {
    fn fmt(&self, f: &mut std::fmt::Formatter) -> std::fmt::Result {
        match self {
            Ev::Map { va, pages: p } => write!(f, "map {va:x} pages {}", pages(p)),
            Ev::Write { va, bytes, val } => write!(f, "write {va:x}+{bytes:x} = {val}"),
            Ev::Read { va, bytes } => write!(f, "read {va:x}+{bytes:x}"),
            Ev::Desc { slot, view: v } => write!(f, "desc {slot} {}", view(v)),
            Ev::Copy { dst, src } => write!(f, "copy {dst} from {src}"),
            Ev::Memcpy { dst, src } => write!(f, "memcpy {dst} from {src}"),
            Ev::Words { dst, view: v } => write!(f, "words {dst} {}", view(v)),
            Ev::Clear { slot } => write!(f, "clear {slot}"),
            Ev::Submit { ops } => {
                let o: Vec<String> = ops.iter().map(|o| match o {
                    GpuOp::Sample { slot, mip } => format!("sample {slot}.{mip}"),
                    GpuOp::Store { slot, mip, val } => format!("store {slot}.{mip} = {val}"),
                    GpuOp::Target { view: v, mip, val } => format!("target ({}) mip {mip} = {val}", view(v)),
                    GpuOp::ReadRaw { va, bytes } => format!("rawread {va:x}+{bytes:x}"),
                    GpuOp::WriteRaw { va, bytes, val } => format!("rawwrite {va:x}+{bytes:x} = {val}"),
                    GpuOp::Map { va, pages: p } => format!("map {va:x} pages {}", pages(p)),
                }).collect();
                write!(f, "submit {}", o.join("; "))
            }
            Ev::End => write!(f, "end"),
            Ev::Advance => write!(f, "advance"),
        }
    }
}
