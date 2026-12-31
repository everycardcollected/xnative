//! texmem's two busy locks, watched the same way as the C side's (include/xn_lockmeter.h): try again for a while before
//! sleeping, and count who waited for whom. Without hooks, or with both switches 0, they are plain mutexes.
use std::ops::{Deref, DerefMut};
use std::panic::Location;
use std::sync::atomic::{AtomicPtr, AtomicU32, Ordering::{Acquire, Relaxed, Release}};
use std::sync::{Mutex, MutexGuard, TryLockError};
use std::time::{Duration, Instant};

/// Laid out as in xn_tm.h. `spin` (us) and `meter` point at the C side's switches.
#[repr(C)]
pub struct Hooks {
    pub spin: *const AtomicU32,
    pub meter: *const AtomicU32,
    pub wait: extern "C" fn(u32, u32, u32, u64, i32),
    pub hold: extern "C" fn(u32, u32, u64),
}
static HOOKS: AtomicPtr<Hooks> = AtomicPtr::new(std::ptr::null_mut());
/// `h` lives as long as the process.
pub fn hook(h: *mut Hooks) { HOOKS.store(h, Release); }

fn switches() -> Option<(&'static Hooks, u32, bool)> {
    // SAFETY: `hook` promises that what is stored stays valid, and so do the two switches in it.
    let h = unsafe { HOOKS.load(Acquire).as_ref() }?;
    let (spin, meter) = unsafe { ((*h.spin).load(Relaxed), (*h.meter).load(Relaxed) != 0) };
    (spin != 0 || meter).then_some((h, spin, meter))
}
fn site(l: &Location) -> u32 { l.line() + if l.file().ends_with("ffi.rs") { 1_000_000 } else { 0 } }

pub struct Lock<T> { m: Mutex<T>, id: u32, holder: AtomicU32 }
pub struct Held<'a, T> { g: Option<MutexGuard<'a, T>>, id: u32, site: u32, since: Option<Instant> }

impl<T> Lock<T> {
    pub fn new(id: u32, v: T) -> Self { Lock { m: Mutex::new(v), id, holder: AtomicU32::new(0) } }
    #[track_caller]
    pub fn take(&self) -> Held<'_, T> {
        let Some((h, spin, meter)) = switches() else { return Held { g: Some(self.m.lock().unwrap()), id: self.id, site: 0, since: None } };
        let site = site(Location::caller());
        let g = match self.m.try_lock() {
            Ok(g) => g,
            Err(TryLockError::Poisoned(e)) => panic!("{e}"),
            Err(TryLockError::WouldBlock) => {
                let (holder, t) = (self.holder.load(Relaxed), Instant::now());
                let (g, slept) = match self.again(t, Duration::from_micros(spin.into())) { Some(g) => (g, false), None => (self.m.lock().unwrap(), true) };
                if meter { (h.wait)(self.id, site, holder, t.elapsed().as_nanos() as u64, slept.into()); }
                g
            }
        };
        self.holder.store(site, Relaxed);
        Held { g: Some(g), id: self.id, site, since: meter.then(Instant::now) }
    }
    fn again(&self, t: Instant, most: Duration) -> Option<MutexGuard<'_, T>> {
        while t.elapsed() < most {
            for _ in 0..8 { std::hint::spin_loop(); }
            if let Ok(g) = self.m.try_lock() { return Some(g); }
        }
        None
    }
    pub fn try_take(&self) -> Option<MutexGuard<'_, T>> { self.m.try_lock().ok() }
}
impl<T> Deref for Held<'_, T> { type Target = T; fn deref(&self) -> &T { self.g.as_ref().unwrap() } }
impl<T> DerefMut for Held<'_, T> { fn deref_mut(&mut self) -> &mut T { self.g.as_mut().unwrap() } }
impl<T> Drop for Held<'_, T> {
    fn drop(&mut self) {
        let held = self.since.map(|t| t.elapsed().as_nanos() as u64);
        self.g = None;
        if let (Some(ns), Some((h, _, true))) = (held, switches()) { (h.hold)(self.id, self.site, ns); }
    }
}
