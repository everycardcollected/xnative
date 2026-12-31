// The surface and its key. Coherence of texture and memory is in `coherence.rs` alone.

use crate::core::ids::{RowId, TexId};

pub const MEM_PAGE: u64 = 65536;

/// Identity of a placed or committed texture. `flags`, `samples` and `has_stencil` are part of it, so textures of
/// different uses never alias. The byte size is on `Surface`, so a cache hit needs no layout computation.
#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub struct PlacedKey {
    pub va: u64,
    pub dim: u8,
    pub samples: u8,
    pub has_stencil: bool,
    pub width: u32,
    pub height: u32,
    pub depth: u16,
    pub mips: u16,
    pub format: u32,
    pub layout: u32,
    pub flags: u32,
}

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq, Hash)]
pub struct ViewDesc {
    pub format: u32,
    pub view_type: u32,
    pub base_level: u16,
    pub levels: u16,
    pub base_slice: u16,
    pub slices: u16,
    pub is_stencil: bool,
}

#[derive(Debug)]
pub struct Surface {
    pub id: TexId,
    pub key: PlacedKey,
    pub placed_key: Option<PlacedKey>,
    pub bytes: u64,
    pub writable: bool,
    pub is_placed: bool,
    pub released: bool,
    pub rows: Vec<RowId>,
    /// Rows still in `RowState::Releasing`. They keep the surface alive until `exec_row_freed`, so `uav_owner_tag(row)`
    /// stays valid for GPU writes in flight after `release_texture`.
    pub releasing_rows: u32,
    /// RTV/DSV bindings. They are independent of SRV/UAV rows and block dematerialization.
    pub target_pins: u32,
    /// Set when an unmap would have evicted the texture while command lists were open or being submitted: the consumer to
    /// wait for. `None`: not waiting.
    pub retire_after_consumer_seq: Option<u64>,
    /// The C side's coherence tag (`TexId` in `tex_store`).
    pub user_tag: u32,
    /// The C side's `GfxXsResource *`, pinned while `placed_pins > 0`.
    pub user_ptr: u64,
    /// Temporary pins of lookup and registration, against a concurrent `placed_evict_range` or `placed_drain_all`.
    pub placed_pins: u32,
    /// Evicted from `placed_map` while pinned; `placed_unpin` then returns `user_ptr`.
    pub placed_evicted: bool,
}

impl Surface {
    #[inline]
    pub fn can_reclaim(&self) -> bool {
        self.released
            && self.rows.is_empty()
            && self.releasing_rows == 0
            && self.placed_pins == 0
            && !self.is_placed
    }
}
