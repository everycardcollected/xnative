//! texmem levels: which levels of the large textures are named and which have memory behind them. It only counts, for the
//! [TM_LEVELS] line (XNATIVE_MEMGATE=1): what normal textures that hold only the levels in use would cost.
//!
//! A change to what a texture is named for, or to its pages, puts it on a list. Once per frame the list is worked off: the
//! new state is compared with that of the frame before, and the sums move by the difference. Several changes of one texture
//! in a frame are one. Nobody walks all records.
use super::NO_PAGE;

/// Granules lo..=hi of the texture hold bytes of this mip of this slice.
#[derive(Copy, Clone, Debug)]
pub struct Span { pub slice: u32, pub mip: u8, pub lo: u32, pub hi: u32 }

/// Bytes are those of a Metal texture without padding. `mixed_bytes`: what a texture would hold for slices without memory,
/// because another slice has the level.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct Sums {
    /// Large textures that something names, and all their levels.
    pub textures: i64,
    pub whole: i64,
    /// All named levels.
    pub named: i64,
    /// ... with a page behind any of their bytes.
    pub paged: i64,
    /// `named` of textures without a page behind any named level.
    pub empty_textures: i64,
    pub empty: i64,
    /// Textures whose finest named level has no page, but a coarser one has.
    pub above: i64,
    /// Levels with a page behind some of their bytes, not all.
    pub partly: i64,
    /// Arrays whose slices start at different levels.
    pub mixed: i64,
    pub mixed_bytes: i64,
}
impl Sums {
    fn add(&mut self, o: &Sums, sign: i64) {
        for (a, b) in [(&mut self.textures, o.textures), (&mut self.whole, o.whole), (&mut self.named, o.named), (&mut self.paged, o.paged),
                       (&mut self.empty_textures, o.empty_textures), (&mut self.empty, o.empty), (&mut self.above, o.above),
                       (&mut self.partly, o.partly), (&mut self.mixed, o.mixed), (&mut self.mixed_bytes, o.mixed_bytes)] { *a += sign * b; }
    }
}
/// Since the last `take_frame`. A change: the first level that is named and has a page is another one than a frame before.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct Frame {
    pub finer: u64,
    pub coarser: u64,
    /// The levels that such a texture had before and has now: a texture made anew must get them again.
    pub kept_bytes: u64,
    pub kept_pieces: u64,
    /// What came with `finer`.
    pub came_bytes: u64,
    /// Textures that had no such level before, or have none now: made or ended in any design.
    pub begun: u64,
    pub begun_bytes: u64,
    pub ended: u64,
    pub looked: u64,
}

#[derive(Copy, Clone, Default)]
struct State { paged: u16, sums: Sums }

struct Tex { spans: Box<[Span]>, slices: u32, bytes: [u64; 16], pieces: [u32; 16], now: State, listed: bool }
fn over(mask: u16) -> impl Iterator<Item = usize> { (0..16).filter(move |m| mask >> m & 1 != 0) }
impl Tex {
    fn sum(&self, mask: u16) -> u64 { over(mask).map(|m| self.bytes[m]).sum() }
    fn state(&self, want: u16, maps: &[u32]) -> State {
        let want = over(want).filter(|m| self.bytes[*m] != 0).fold(0u16, |a, m| a | 1 << m);
        if want == 0 { return State::default(); }
        let (mut paged, mut firsts, mut lacks) = (0u16, 0u32, 0u64);
        let mut partly = 0u16;
        // The spans are in the order of the slices. `each` gets the levels of one slice with a page.
        let slices = |each: &mut dyn FnMut(u16), partly: &mut u16| {
            let (mut any, mut at) = (0u16, 0);
            for s in &*self.spans {
                if s.slice != at { each(any); any = 0; at = s.slice; }
                let bit = 1u16 << s.mip;
                if want & bit == 0 { continue; }
                let (mut yes, mut no) = (false, false);
                for p in &maps[s.lo as usize..=s.hi as usize] { if *p == NO_PAGE { no = true } else { yes = true } }
                if yes { any |= bit; }
                if yes && no { *partly |= bit; }
            }
            each(any);
        };
        slices(&mut |any| { paged |= any; firsts |= 1 << any.trailing_zeros(); }, &mut partly);
        let mixed = self.slices > 1 && firsts.count_ones() > 1;
        if mixed {
            slices(&mut |any| lacks += self.sum(paged & !any) / u64::from(self.slices), &mut partly);
        }
        let (named, held) = (self.sum(want) as i64, self.sum(paged) as i64);
        let on = |b: bool| i64::from(b);
        State { paged, sums: Sums {
            textures: 1, whole: self.sum(!0) as i64, named, paged: held, empty_textures: on(paged == 0), empty: if paged == 0 { named } else { 0 },
            above: on(paged != 0 && paged.trailing_zeros() > want.trailing_zeros()), partly: i64::from(partly.count_ones()),
            mixed: on(mixed), mixed_bytes: lacks as i64,
        } }
    }
}

#[derive(Default)]
pub struct Levels {
    at: Vec<Option<Box<Tex>>>,   // by record slot
    list: Vec<u32>,
    pub sums: Sums,
    frame: Frame,
}
impl Levels {
    /// `bytes`, `pieces`: per mip, all slices. The state is read at the next frame.
    pub fn watch(&mut self, slot: u32, spans: Vec<Span>, slices: u32, bytes: [u64; 16], pieces: [u32; 16]) {
        self.forget(slot);
        if self.at.len() <= slot as usize { self.at.resize_with(slot as usize + 1, || None); }
        self.at[slot as usize] = Some(Box::new(Tex { spans: spans.into(), slices, bytes, pieces, now: State::default(), listed: false }));
        self.touch(slot);
    }
    pub fn touch(&mut self, slot: u32) {
        if let Some(Some(t)) = self.at.get_mut(slot as usize) && !t.listed { t.listed = true; self.list.push(slot); }
    }
    /// The record is gone.
    pub fn forget(&mut self, slot: u32) {
        let Some(t) = self.at.get_mut(slot as usize).and_then(Option::take) else { return };
        self.sums.add(&t.now.sums, -1);
        if t.now.paged != 0 { self.frame.ended += 1; }
    }
    pub fn take_list(&mut self) -> Vec<u32> { std::mem::take(&mut self.list) }
    pub fn look(&mut self, slot: u32, want: u16, maps: &[u32]) {
        let Some(Some(t)) = self.at.get_mut(slot as usize) else { return };
        if !std::mem::take(&mut t.listed) { return; }
        let new = t.state(want, maps);
        let old = std::mem::replace(&mut t.now, new);
        self.sums.add(&old.sums, -1);
        self.sums.add(&new.sums, 1);
        let f = &mut self.frame;
        f.looked += 1;
        if old.paged == 0 && new.paged == 0 { return; }
        if old.paged == 0 { f.begun += 1; f.begun_bytes += t.sum(new.paged); return; }
        if new.paged == 0 { f.ended += 1; return; }
        let (a, b) = (old.paged.trailing_zeros(), new.paged.trailing_zeros());
        if a == b { return; }
        if b < a { f.finer += 1; f.came_bytes += t.sum(new.paged & !old.paged); } else { f.coarser += 1; }
        f.kept_bytes += t.sum(old.paged & new.paged);
        f.kept_pieces += over(old.paged & new.paged).map(|m| u64::from(t.pieces[m])).sum::<u64>();
    }
    pub fn take_frame(&mut self) -> Frame { std::mem::take(&mut self.frame) }
}
