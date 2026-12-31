// Ordered effects returned by ResourceAuthority, for the caller to carry out. No callback runs with a lock held.

use crate::core::ids::RowId;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Effect {
    /// For the exec thread: publish VIEWS[row] with `execViewRow`. Not returned when the view already had a row, so
    /// `execViewRow` is never called twice on a bound row.
    PublishRow {
        row: RowId,
        generation: u32,
    },
    /// For the exec thread: point VIEWS[row] at the always-resident dummy (never zero), release the row with
    /// `execRowReleaseAfterQueued`, then report `xn_ra_exec_row_freed(row, generation)`.
    ClearRow {
        row: RowId,
        generation: u32,
    },
}
