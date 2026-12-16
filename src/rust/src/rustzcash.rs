// Catch documentation errors caused by code changes.
#![deny(broken_intra_doc_links)]

/// Read-only candidate verification, excluded from normal node builds.
///
/// # Safety
/// Non-null pointers must reference readable, immutable buffers of the supplied lengths.
#[cfg(feature = "pq-shielded-experiment")]
#[no_mangle]
pub unsafe extern "C" fn librustzcash_pqsh_verify_experiment(
    statement: *const u8,
    statement_len: usize,
    proof: *const u8,
    proof_len: usize,
) -> i32 {
    unsafe {
        pq_shielded_stark_benchmark::ffi::olc_pqsh_verify_experiment(
            statement,
            statement_len,
            proof,
            proof_len,
        )
    }
}

/// Fixed-width experimental tree hashing, excluded from normal node builds.
///
/// # Safety
/// Required inputs reference five readable u64 words; output references five writable words.
#[cfg(feature = "pq-shielded-experiment")]
#[no_mangle]
pub unsafe extern "C" fn librustzcash_pqsh_tree_hash(
    kind: u8,
    left: *const u64,
    right: *const u64,
    output: *mut u64,
) -> i32 {
    unsafe { pq_shielded_stark_benchmark::ffi::olc_pqsh_tree_hash(kind, left, right, output) }
}

use blake2s_simd::Params as Blake2sParams;
use ff::{Field, PrimeField};
use group::GroupEncoding;
use jubjub::Fr;
use libc::{c_uchar, size_t};
use rand_core::OsRng;
use std::{ops::Mul, slice};
use zcash_note_encryption::Domain;
use zcash_primitives::{
    block::equihash,
    consensus::TestNetwork,
    constants::{CRH_IVK_PERSONALIZATION, PROOF_GENERATION_KEY_GENERATOR, SPENDING_KEY_GENERATOR},
    sapling::{
        keys::{DiversifiedTransmissionKey, EphemeralSecretKey, NullifierDerivingKey},
        merkle_hash,
        note_encryption::SaplingDomain,
        value::NoteValue,
        Diversifier, Note, PaymentAddress, Rseed,
    },
    zip32,
};
// Only the separate legacy manifest supplies Groth16 or parameter loading.
#[cfg(not(feature = "pq-shielded-experiment"))]
include!("legacy_proofs.rs");

#[cfg(all(test, not(feature = "pq-shielded-experiment")))]
mod tests;

/// Reads an FrRepr from [u8] of length 32
/// This will panic (abort) if length provided is
/// not correct
fn read_fs(from: &[u8]) -> Option<Fr> {
    assert_eq!(from.len(), 32);

    let f = Fr::from_bytes(from.try_into().ok()?);

    if f.is_some().into() {
        Some(f.unwrap())
    } else {
        None
    }
}

#[no_mangle]
pub extern "system" fn librustzcash_tree_uncommitted(result: *mut [c_uchar; 32]) {
    let tmp = Fr::one();

    // Should be okay, caller is responsible for ensuring the pointer
    // is a valid pointer to 32 bytes that can be mutated.
    let result = unsafe { &mut *result };

    *result = tmp.to_bytes();
}

#[no_mangle]
pub extern "system" fn librustzcash_merkle_hash(
    depth: size_t,
    a: *const [c_uchar; 32],
    b: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) {
    let tmp = unsafe { merkle_hash(depth, &*a, &*b) };

    // Should be okay, caller is responsible for ensuring the pointer
    // is a valid pointer to 32 bytes that can be mutated.
    let result = unsafe { &mut *result };

    *result = tmp;
}

#[no_mangle] // ToScalar
pub extern "system" fn librustzcash_to_scalar(
    input: *const [c_uchar; 64],
    result: *mut [c_uchar; 32],
) {
    // Should be okay, because caller is responsible for ensuring
    // the pointer is a valid pointer to 32 bytes, and that is the
    // size of the representation
    let scalar = Fr::from_bytes_wide(&mut unsafe { *input });

    unsafe { *result = scalar.to_bytes() };
}

#[no_mangle]
pub extern "system" fn librustzcash_ask_to_ak(
    ask: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) {
    let ask = read_fs(unsafe { &*ask }).expect("ask should be a valid Fr");
    let ak = SPENDING_KEY_GENERATOR * ask;

    let result = unsafe { &mut *result };

    *result = ak.to_bytes();
}

#[no_mangle]
pub extern "system" fn librustzcash_nsk_to_nk(
    nsk: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) {
    let nsk = read_fs(unsafe { &*nsk }).expect("nsk should be a valid Fr");
    let nk = PROOF_GENERATION_KEY_GENERATOR * nsk;

    let result = unsafe { &mut *result };

    *result = nk.to_bytes();
}

#[no_mangle]
pub extern "system" fn librustzcash_crh_ivk(
    ak: *const [c_uchar; 32],
    nk: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) {
    let ak = unsafe { &*ak };
    let nk = unsafe { &*nk };

    let mut h = Blake2sParams::new()
        .hash_length(32)
        .personal(CRH_IVK_PERSONALIZATION)
        .to_state();
    h.update(ak);
    h.update(nk);
    let mut h = h.finalize().as_ref().to_vec();

    // Drop the last five bits, so it can be interpreted as a scalar.
    h[31] &= 0b0000_0111;

    let result = unsafe { &mut *result };

    result.copy_from_slice(&h);
}

#[no_mangle]
pub extern "system" fn librustzcash_check_diversifier(diversifier: *const [c_uchar; 11]) -> bool {
    let diversifier = Diversifier(unsafe { *diversifier });
    diversifier.g_d().is_some()
}

#[no_mangle]
pub extern "system" fn librustzcash_ivk_to_pkd(
    ivk: *const [c_uchar; 32],
    diversifier: *const [c_uchar; 11],
    result: *mut [c_uchar; 32],
) -> bool {
    let Some(ivk) = read_fs(unsafe { &*ivk }) else { return false };
    let diversifier = Diversifier(unsafe { *diversifier });
    if let Some(g_d) = diversifier.g_d() {
        let pk_d = g_d.mul(ivk);

        let result = unsafe { &mut *result };
        *result = pk_d.to_bytes();

        true
    } else {
        false
    }
}

/// Test generation of commitment randomness
#[test]
fn test_gen_r() {
    let mut r1 = [0u8; 32];
    let mut r2 = [0u8; 32];

    // Verify different r values are generated
    librustzcash_sapling_generate_r(&mut r1);
    librustzcash_sapling_generate_r(&mut r2);
    assert_ne!(r1, r2);

    // Verify r values are valid in the field
    let _ = jubjub::Scalar::from_bytes(&r1).unwrap();
    let _ = jubjub::Scalar::from_bytes(&r2).unwrap();
}

/// Return 32 byte random scalar, uniformly.
#[no_mangle]
pub extern "system" fn librustzcash_sapling_generate_r(result: *mut [c_uchar; 32]) {
    // create random 64 byte buffer
    let rng = OsRng;

    // reduce to uniform value
    let r = Fr::random(rng);
    let result = unsafe { &mut *result };
    *result = r.to_bytes();
}

// Private utility function to get Note from C parameters
fn priv_get_note(
    diversifier: *const [c_uchar; 11],
    pk_d: *const [c_uchar; 32],
    value: u64,
    r: *const [c_uchar; 32],
) -> Result<Note, ()> {
    let mut bytes = [0; 43];
    bytes[0..11].copy_from_slice(&unsafe { *diversifier });
    bytes[11..].copy_from_slice(&unsafe { *pk_d });
    let Some(payment_addr) = PaymentAddress::from_bytes(&bytes) else { return Err(()) };

    // Deserialize randomness
    let r = {
        let r = Fr::from_repr(unsafe { *r });
        if r.is_some().into() {
            r.unwrap()
        } else {
            return Err(());
        }
    };

    let note = Note::from_parts(
        payment_addr,
        NoteValue::from_raw(value),
        Rseed::BeforeZip212(r),
    );

    Ok(note)
}

/// Compute Sapling note nullifier.
#[no_mangle]
pub extern "system" fn librustzcash_sapling_compute_nf(
    diversifier: *const [c_uchar; 11],
    pk_d: *const [c_uchar; 32],
    value: u64,
    r: *const [c_uchar; 32],
    _ak: *const [c_uchar; 32],
    nk: *const [c_uchar; 32],
    position: u64,
    result: *mut [c_uchar; 32],
) -> bool {
    let note = match priv_get_note(diversifier, pk_d, value, r) {
        Ok(p) => p,
        Err(_) => return false,
    };

    // The ak is unused to generate a nullifer.
    /*
    let ak = {
        let ak = jubjub::SubgroupPoint::from_bytes(&(unsafe { *ak }));
        if ak.is_some().into() {
            ak.unwrap()
        } else {
            return false;
        }
    };
     */
    let nk = {
        let nk = jubjub::SubgroupPoint::from_bytes(&(unsafe { *nk }));
        if nk.is_some().into() {
            NullifierDerivingKey(nk.unwrap())
        } else {
            return false;
        }
    };

    let nf = note.nf(&nk, position);
    let result = unsafe { &mut *result };
    result.copy_from_slice(&nf.0);

    true
}

/// Compute Sapling note commitment.
#[no_mangle]
pub extern "system" fn librustzcash_sapling_compute_cm(
    diversifier: *const [c_uchar; 11],
    pk_d: *const [c_uchar; 32],
    value: u64,
    r: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) -> bool {
    let note = match priv_get_note(diversifier, pk_d, value, r) {
        Ok(p) => p,
        Err(_) => return false,
    };

    let result = unsafe { &mut *result };
    *result = note.cmu().to_bytes();

    true
}

#[no_mangle]
pub extern "system" fn librustzcash_sapling_ka_agree(
    p: *const [c_uchar; 32],
    sk: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) -> bool {
    let esk = {
        let esk = EphemeralSecretKey::from_bytes(&unsafe { *sk });
        if esk.is_some().into() {
            esk.unwrap()
        } else {
            return false;
        }
    };
    let p = {
        let p = DiversifiedTransmissionKey::from_bytes(&unsafe { *p });
        if p.is_some().into() {
            p.unwrap()
        } else {
            return false;
        }
    };

    let shared_secret = SaplingDomain::<TestNetwork>::ka_agree_enc(&esk, &p);
    unsafe { *result = shared_secret.0.to_bytes() };

    true
}

#[no_mangle]
pub extern "system" fn librustzcash_sapling_ka_derivepublic(
    diversifier: *const [c_uchar; 11],
    esk: *const [c_uchar; 32],
    result: *mut [c_uchar; 32],
) -> bool {
    let diversifier = Diversifier(unsafe { *diversifier });

    // Compute g_d from the diversifier
    let g_d = match diversifier.g_d() {
        Some(g) => g,
        None => return false,
    };

    // Deserialize esk
    let esk = {
        let esk = Fr::from_repr(unsafe { *esk });
        if esk.is_some().into() {
            esk.unwrap()
        } else {
            return false;
        }
    };

    let p = g_d.mul(esk);

    let result = unsafe { &mut *result };
    *result = p.to_bytes();

    true
}

#[no_mangle]
pub extern "system" fn librustzcash_eh_isvalid(
    n: u32,
    k: u32,
    input: *const c_uchar,
    input_len: size_t,
    nonce: *const c_uchar,
    nonce_len: size_t,
    soln: *const c_uchar,
    soln_len: size_t,
) -> bool {
    if (k >= n) || (n % 8 != 0) || (soln_len != (1 << k) * ((n / (k + 1)) as usize + 1) / 8) {
        return false;
    }
    let rs_input = unsafe { slice::from_raw_parts(input, input_len) };
    let rs_nonce = unsafe { slice::from_raw_parts(nonce, nonce_len) };
    let rs_soln = unsafe { slice::from_raw_parts(soln, soln_len) };
    equihash::is_valid_solution(n, k, rs_input, rs_nonce, rs_soln).is_ok()
}

#[no_mangle]
pub extern "system" fn librustzcash_zip32_xsk_master(
    seed: *const c_uchar,
    seedlen: size_t,
    xsk_master: *mut [c_uchar; 169],
) {
    let seed = unsafe { std::slice::from_raw_parts(seed, seedlen) };

    let xsk = zip32::ExtendedSpendingKey::master(seed);
    let mut bytes = [0u8; 169];

    xsk.write(&mut bytes.as_mut_slice())
        .expect("should be able to serialize an ExtendedSpendingKey");
    *unsafe { &mut *xsk_master } = bytes;
}

#[no_mangle]
pub extern "system" fn librustzcash_zip32_xsk_derive(
    xsk_parent: *const [c_uchar; 169],
    i: u32,
    xsk_i: *mut [c_uchar; 169],
) {
    let xsk_parent = zip32::ExtendedSpendingKey::read(&unsafe { *xsk_parent }[..])
        .expect("valid ExtendedSpendingKey");
    let i = zip32::ChildIndex::from_index(i);

    let xsk = xsk_parent.derive_child(i);
    let mut bytes = [0u8; 169];
    xsk.write(&mut bytes.as_mut_slice())
        .expect("should be able to serialize an ExtendedSpendingKey");
    *unsafe { &mut *xsk_i } = bytes;
}

#[no_mangle]
pub extern "system" fn librustzcash_zip32_xfvk_derive(
    xfvk_parent: *const [c_uchar; 169],
    i: u32,
    xfvk_i: *mut [c_uchar; 169],
) -> bool {
    let xfvk_parent = zip32::ExtendedFullViewingKey::read(&unsafe { *xfvk_parent }[..])
        .expect("valid ExtendedFullViewingKey");
    let i = zip32::ChildIndex::from_index(i);

    let xfvk = match xfvk_parent.derive_child(i) {
        Ok(xfvk) => xfvk,
        Err(_) => return false,
    };

    let mut bytes = [0u8; 169];
    xfvk.write(&mut bytes.as_mut_slice())
        .expect("should be able to serialize an ExtendedFullViewingKey");
    unsafe { *xfvk_i = bytes };
    true
}

#[no_mangle]
pub extern "system" fn librustzcash_zip32_xfvk_address(
    xfvk: *const [c_uchar; 169],
    j: *const [c_uchar; 11],
    j_ret: *mut [c_uchar; 11],
    addr_ret: *mut [c_uchar; 43],
) -> bool {
    let xfvk = zip32::ExtendedFullViewingKey::read(&unsafe { *xfvk }[..])
        .expect("valid ExtendedFullViewingKey");
    let j = zip32::DiversifierIndex(unsafe { *j });

    let (diversifier_index, addr) = match xfvk.find_address(j) {
        Some(addr) => addr,
        None => return false,
    };

    let j_ret = unsafe { &mut *j_ret };
    let addr_ret = unsafe { &mut *addr_ret };

    *j_ret = diversifier_index.0;
    *addr_ret = addr.to_bytes();

    true
}
