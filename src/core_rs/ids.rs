// Typed generational ids: a reused slot can't be taken for its former owner, and raw integers can't be mixed up.

#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub struct TexId(pub u64);

impl TexId {
    pub const INVALID: TexId = TexId(0);

    #[inline]
    pub fn new(index: u32, generation: u32) -> Self {
        debug_assert!(index != 0 && generation != 0);
        TexId(((generation as u64) << 32) | (index as u64))
    }

    #[inline]
    pub fn index(self) -> u32 {
        (self.0 & 0xFFFF_FFFF) as u32
    }

    #[inline]
    pub fn generation(self) -> u32 {
        (self.0 >> 32) as u32
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub struct RowId(pub u32);

impl RowId {
    pub const NULL: RowId = RowId(0);
}

#[inline]
pub fn next_nonzero_gen(cur: u32) -> u32 {
    let n = cur.wrapping_add(1);
    if n == 0 { 1 } else { n }
}
