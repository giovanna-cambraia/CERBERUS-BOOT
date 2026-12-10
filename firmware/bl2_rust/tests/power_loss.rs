//! Power-loss sweeps on a fault-injecting NOR flash model.
//!
//! Fault model (per byte operation, one byte "in flight" when power dies):
//!   * Clean: the in-flight byte is left untouched.
//!   * Torn program: each bit that the program would have cleared either made
//!     it or did not (per bit, random subset). Bits are only ever cleared.
//!   * Torn erase: the in-flight byte is left in an arbitrary state (an
//!     indeterminate cell can read either way).
//! After the cut every flash operation fails until `power_on` is called.
//! Randomness is a fixed-seed xorshift, so every failure reproduces exactly.
//!
//! Checks:
//!   1. commit sweep at the production sector size (4096), torn variants;
//!   2. whole OTA lifecycle sweep (begin_update .. confirm, twice), with a cut
//!      at every byte operation, then a SECOND cut at every byte operation of
//!      the recovery boot. Uses 64-byte sectors (same abstraction as ADR-006)
//!      to keep the double sweep fast; the logic does not depend on the size.
//!
//! Invariant after every cut: the surviving record is either the last fully
//! committed one or the one being committed, and select_boot still boots.
//!
//! Not modelled: bit rot / read disturb of already-written cells, programming
//! a byte twice with a partial pattern, erase order other than ascending.

use cerberus_bl2::boot::{select_boot, BootMode, BootPlan, Config, SlotVerifier};
use cerberus_bl2::error::Error;
use cerberus_bl2::flash::{FlashError, FlashMemory};
use cerberus_bl2::memmap::NV_STATE;
use cerberus_bl2::nv::{NvState, NvStore, Slot, SlotStatus, RECORD_SIZE};

const BASE: u32 = NV_STATE.start;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tear {
    Clean,
    Torn,
}

const VARIANTS: [(Tear, u64); 4] =
    [(Tear::Clean, 0), (Tear::Torn, 1), (Tear::Torn, 2), (Tear::Torn, 3)];

/// NOR flash with `S`-byte sectors and a scheduled power cut.
#[derive(Clone)]
struct FaultyFlash<const S: usize> {
    base: u32,
    mem: Vec<u8>,
    /// byte operations (erase or program) completed since power-on
    ops: usize,
    /// power dies when `ops` reaches this value
    cut_at: Option<usize>,
    tear: Tear,
    rng: u64,
    dead: bool,
    /// every fully programmed, valid NV record: (ops after the write, record)
    log: Vec<(usize, NvState)>,
}

impl<const S: usize> FaultyFlash<S> {
    fn new(base: u32, size: usize) -> Self {
        FaultyFlash {
            base,
            mem: vec![0xFF; size],
            ops: 0,
            cut_at: None,
            tear: Tear::Clean,
            rng: 1,
            dead: false,
            log: Vec::new(),
        }
    }

    /// power is (back) on, no cut scheduled
    fn power_on(&mut self) {
        self.ops = 0;
        self.cut_at = None;
        self.dead = false;
        self.log.clear();
    }

    /// power is on and will die when the `cut_at`-th byte operation starts
    fn arm(&mut self, cut_at: usize, tear: Tear, seed: u64) {
        self.power_on();
        self.cut_at = Some(cut_at);
        self.tear = tear;
        self.rng = seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1;
    }

    fn next_rand(&mut self) -> u8 {
        let mut x = self.rng;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.rng = x;
        (x >> 24) as u8
    }

    fn offset(&self, addr: u32, len: usize) -> Result<usize, FlashError> {
        let off = addr.checked_sub(self.base).ok_or(FlashError::OutOfRange)? as usize;
        if off + len > self.mem.len() {
            return Err(FlashError::OutOfRange);
        }
        Ok(off)
    }

    /// one byte operation: erase the byte, or program it with `val`
    fn step(&mut self, idx: usize, val: u8, erase: bool) -> Result<(), FlashError> {
        if self.dead {
            return Err(FlashError::Device);
        }
        if self.cut_at == Some(self.ops) {
            self.dead = true;
            if self.tear == Tear::Torn {
                let old = self.mem[idx];
                let r = self.next_rand();
                self.mem[idx] = if erase {
                    r
                } else {
                    // bits the program would clear; a random subset made it
                    let diff = old & !val;
                    old ^ (diff & r)
                };
            }
            return Err(FlashError::Device);
        }
        self.ops += 1;
        self.mem[idx] = if erase { 0xFF } else { self.mem[idx] & val };
        Ok(())
    }
}

impl<const S: usize> FlashMemory for FaultyFlash<S> {
    const SECTOR_SIZE: u32 = S as u32;

    fn read(&self, addr: u32, buf: &mut [u8]) -> Result<(), FlashError> {
        let i = self.offset(addr, buf.len())?;
        buf.copy_from_slice(&self.mem[i..i + buf.len()]);
        Ok(())
    }

    fn erase_sector(&mut self, addr: u32) -> Result<(), FlashError> {
        let i = self.offset(addr, S)?;
        if i % S != 0 {
            return Err(FlashError::OutOfRange);
        }
        for b in i..i + S {
            self.step(b, 0xFF, true)?;
        }
        Ok(())
    }

    fn write(&mut self, addr: u32, data: &[u8]) -> Result<(), FlashError> {
        let i = self.offset(addr, data.len())?;
        for (k, &d) in data.iter().enumerate() {
            self.step(i + k, d, false)?;
        }
        if let Ok(rec) = <[u8; RECORD_SIZE]>::try_from(data) {
            if let Some(st) = NvState::decode(&rec) {
                self.log.push((self.ops, st));
            }
        }
        Ok(())
    }
}

struct FakeVerifier {
    a: Result<u32, Error>,
    b: Result<u32, Error>,
}

impl FakeVerifier {
    fn ok(a_secver: u32, b_secver: u32) -> Self {
        FakeVerifier { a: Ok(a_secver), b: Ok(b_secver) }
    }
}

impl SlotVerifier for FakeVerifier {
    fn verify_slot(&mut self, slot: Slot) -> Result<u32, Error> {
        match slot {
            Slot::A => self.a,
            Slot::B => self.b,
        }
    }
}

/// every image in flash is intact: only the NV state can be damaged here
fn recovery_verifier() -> FakeVerifier {
    FakeVerifier::ok(3, 2)
}

fn plan(slot: Slot, mode: BootMode, counter_target: Option<u32>) -> BootPlan {
    BootPlan { slot, mode, counter_target }
}

fn fresh<const S: usize>() -> FaultyFlash<S> {
    FaultyFlash::new(BASE, 2 * S)
}

fn mix(seed: u64, c: usize) -> u64 {
    seed.wrapping_mul(1_000_003).wrapping_add(c as u64)
}

/// the NV record that a reboot would see (None = no valid record = factory)
fn survivor<const S: usize>(flash: &FaultyFlash<S>) -> Option<NvState> {
    let mut f = flash.clone();
    f.power_on();
    NvStore::new(f, BASE)
        .load()
        .expect("reading the NV state must never fail")
}

/// `after` must be the last commit that finished before the cut, or the one
/// in flight (it can land completely if the cut hits its very last bit).
fn assert_survivor(
    ctx: &str,
    prev: Option<NvState>,
    reference: &[(usize, NvState)],
    cut: usize,
    after: Option<NvState>,
) {
    let done = reference.iter().take_while(|(end, _)| *end <= cut).count();
    let last_done = if done == 0 { prev } else { Some(reference[done - 1].1) };
    let in_flight = reference.get(done).map(|(_, s)| *s);
    let ok = after == last_done || (in_flight.is_some() && after == in_flight);
    assert!(
        ok,
        "{ctx}: survivor {after:?}, expected {last_done:?} or {in_flight:?}"
    );
}

/// power is back: the boot selection must succeed and leave consistent state
fn assert_boots<const S: usize>(ctx: &str, mut flash: FaultyFlash<S>) {
    flash.power_on();
    let mut store = NvStore::new(flash, BASE);
    let mut v = recovery_verifier();
    let cfg = Config::default();
    let p = select_boot(&mut store, &mut v, &cfg)
        .unwrap_or_else(|e| panic!("{ctx}: boot halted with {e:?}"));
    let st = store.load().unwrap().unwrap_or_else(NvState::factory);
    match p.mode {
        BootMode::Trial => {
            assert_eq!(
                st.status(p.slot),
                SlotStatus::Testing,
                "{ctx}: trial boot of a slot that is not Testing"
            );
            assert!(st.trials_left < cfg.trial_boots, "{ctx}: too many trials left");
            assert_eq!(p.counter_target, None, "{ctx}: trial boot must not burn the counter");
        }
        BootMode::Normal => {
            assert_eq!(
                st.status(p.slot),
                SlotStatus::Confirmed,
                "{ctx}: normal boot of a slot that is not Confirmed"
            );
            assert_eq!(st.active, p.slot, "{ctx}: active must follow the booted slot");
            assert!(p.counter_target.is_some(), "{ctx}: normal boot must target a counter value");
        }
    }
}

/// A full OTA lifecycle, twice (A -> B, then B -> A): 8 commits, 4 boots.
/// Stops at the first error, which is how a power cut shows up.
fn lifecycle<const S: usize>(
    store: &mut NvStore<FaultyFlash<S>>,
) -> Result<Vec<BootPlan>, ()> {
    let cfg = Config::default();
    let mut v = FakeVerifier::ok(1, 2);
    let mut plans = Vec::new();

    store.begin_update(Slot::B).map_err(|_| ())?;
    store.mark_pending(Slot::B).map_err(|_| ())?;
    plans.push(select_boot(store, &mut v, &cfg).map_err(|_| ())?);
    store.confirm(Slot::B).map_err(|_| ())?;
    plans.push(select_boot(store, &mut v, &cfg).map_err(|_| ())?);

    store.begin_update(Slot::A).map_err(|_| ())?;
    v.a = Ok(3); // the new image written into A
    store.mark_pending(Slot::A).map_err(|_| ())?;
    plans.push(select_boot(store, &mut v, &cfg).map_err(|_| ())?);
    store.confirm(Slot::A).map_err(|_| ())?;
    plans.push(select_boot(store, &mut v, &cfg).map_err(|_| ())?);

    Ok(plans)
}

fn reference_lifecycle<const S: usize>() -> (usize, Vec<(usize, NvState)>) {
    let mut store = NvStore::new(fresh::<S>(), BASE);
    lifecycle(&mut store).expect("the fault-free lifecycle must succeed");
    let f = store.into_flash();
    (f.ops, f.log)
}

fn reference_recovery<const S: usize>(powered: &FaultyFlash<S>) -> (usize, Vec<(usize, NvState)>) {
    let mut f = powered.clone();
    f.power_on();
    let mut store = NvStore::new(f, BASE);
    let mut v = recovery_verifier();
    select_boot(&mut store, &mut v, &Config::default())
        .expect("recovery boot must succeed when every image is good");
    let f = store.into_flash();
    (f.ops, f.log)
}

fn sweep_single_commit<const S: usize>(variants: &[(Tear, u64)]) {
    let mut store = NvStore::new(fresh::<S>(), BASE);
    let mut last = store.commit(NvState::factory()).unwrap();

    // three rounds, so both sectors are the write target
    for round in 0..3u8 {
        let mut desired = last;
        desired.trials_left = round + 1;

        let mut f = store.flash().clone();
        f.power_on();
        let mut ref_store = NvStore::new(f, BASE);
        let expected = ref_store.commit(desired).unwrap();
        let rf = ref_store.into_flash();
        let total = rf.ops;
        assert_eq!(total, S + RECORD_SIZE, "one erase plus one record");
        let reference = rf.log;

        for &(tear, seed) in variants {
            for cut in 0..=total + 1 {
                let mut f = store.flash().clone();
                f.arm(cut, tear, mix(seed, cut));
                let mut s = NvStore::new(f, BASE);
                let _ = s.commit(desired); // may fail: the power went away
                let after = survivor(s.flash());
                let ctx = format!("commit round {round}, cut {cut} ({tear:?}, seed {seed})");
                assert_survivor(&ctx, Some(last), &reference, cut, after);
            }
        }
        last = store.commit(desired).unwrap();
        assert_eq!(last, expected);
    }
}

fn sweep_lifecycle<const S: usize>() {
    let (total, reference) = reference_lifecycle::<S>();

    for &(tear, seed) in VARIANTS.iter() {
        for c1 in 0..=total + 1 {
            // first cut, somewhere in the lifecycle
            let mut flash = fresh::<S>();
            flash.arm(c1, tear, mix(seed, c1));
            let mut store = NvStore::new(flash, BASE);
            let _ = lifecycle(&mut store);
            let mut cut1 = store.into_flash();

            let ctx = format!("lifecycle cut {c1} ({tear:?}, seed {seed})");
            let after1 = survivor(&cut1);
            assert_survivor(&ctx, None, &reference, c1, after1);

            // second cut, somewhere in the recovery boot
            cut1.power_on();
            let (n2, ref2) = reference_recovery(&cut1);
            for c2 in 0..=n2 + 1 {
                let mut f = cut1.clone();
                f.arm(c2, tear, mix(seed ^ 0xABCD, c2));
                let mut s = NvStore::new(f, BASE);
                let mut v = recovery_verifier();
                let _ = select_boot(&mut s, &mut v, &Config::default());
                let f = s.into_flash();

                let ctx2 = format!("{ctx}, then recovery cut {c2}");
                assert_survivor(&ctx2, after1, &ref2, c2, survivor(&f));
                assert_boots(&ctx2, f);
            }

            // and the single-cut result must boot on its own
            assert_boots(&ctx, cut1);
        }
    }
}

#[test]
fn fault_model_is_sane() {
    let mut b = [0u8; 1];

    // NOR semantics: erased reads 0xFF, programming only clears bits
    let mut f = FaultyFlash::<64>::new(BASE, 128);
    f.read(BASE, &mut b).unwrap();
    assert_eq!(b[0], 0xFF);
    f.write(BASE, &[0xF0]).unwrap();
    f.write(BASE, &[0x3C]).unwrap();
    f.read(BASE, &mut b).unwrap();
    assert_eq!(b[0], 0x30);

    // clean cut: the byte in flight is untouched, then everything fails
    let mut f = FaultyFlash::<64>::new(BASE, 128);
    f.arm(0, Tear::Clean, 1);
    assert_eq!(f.write(BASE, &[0x00]), Err(FlashError::Device));
    f.read(BASE, &mut b).unwrap();
    assert_eq!(b[0], 0xFF);
    assert_eq!(f.write(BASE + 1, &[0x00]), Err(FlashError::Device));
    f.read(BASE + 1, &mut b).unwrap();
    assert_eq!(b[0], 0xFF);

    // torn program of 0xFF -> 0x0F: the low nibble must stay set, the high
    // nibble can be any subset; and both extremes must show up over the seeds
    let (mut saw_untouched, mut saw_complete) = (false, false);
    for seed in 0..256u64 {
        let mut f = FaultyFlash::<64>::new(BASE, 128);
        f.arm(0, Tear::Torn, seed);
        assert_eq!(f.write(BASE, &[0x0F]), Err(FlashError::Device));
        f.read(BASE, &mut b).unwrap();
        assert_eq!(b[0] & 0x0F, 0x0F, "seed {seed}: a bit that must stay 1 was cleared");
        saw_untouched |= b[0] == 0xFF;
        saw_complete |= b[0] == 0x0F;
    }
    assert!(saw_untouched && saw_complete, "the per-bit tear never hit an extreme");

    // after power_on the flash works again
    let mut f = FaultyFlash::<64>::new(BASE, 128);
    f.arm(0, Tear::Clean, 1);
    let _ = f.write(BASE, &[0x00]);
    f.power_on();
    f.write(BASE, &[0x00]).unwrap();
}

#[test]
fn reference_lifecycle_is_as_designed() {
    let mut store = NvStore::new(fresh::<64>(), BASE);
    let plans = lifecycle(&mut store).expect("fault-free lifecycle");
    assert_eq!(
        plans,
        vec![
            plan(Slot::B, BootMode::Trial, None),
            plan(Slot::B, BootMode::Normal, Some(2)),
            plan(Slot::A, BootMode::Trial, None),
            plan(Slot::A, BootMode::Normal, Some(3)),
        ]
    );
    let f = store.into_flash();
    assert_eq!(f.log.len(), 8, "8 commits expected");
    assert_eq!(f.ops, 8 * (64 + RECORD_SIZE));
    let seqs: Vec<u32> = f.log.iter().map(|(_, s)| s.seq).collect();
    assert_eq!(seqs, (1..=8).collect::<Vec<u32>>());
}

#[test]
fn commit_power_loss_production_geometry() {
    // 4096-byte sectors, clean cut plus two torn patterns
    sweep_single_commit::<4096>(&VARIANTS[..3]);
}

#[test]
fn commit_power_loss_small_sectors_all_variants() {
    sweep_single_commit::<64>(&VARIANTS);
}

#[test]
fn lifecycle_survives_single_and_double_power_loss() {
    sweep_lifecycle::<64>();
}
