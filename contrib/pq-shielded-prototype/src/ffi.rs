//! Bounded public statement bridge for the offline experiment only.
use crate::payment::{Action, Payment, EXPERIMENT_ID, MAX_MONEY};
use triton_vm::prelude::{BFieldElement, Digest};

const MAGIC: &[u8; 8] = b"OLCSHLD0";
pub const MAX_STATEMENT_BYTES: usize = 119 + 4 * 40 + 4096;

fn check_statement(payment: &Payment) -> Result<(), &'static str> {
    payment.check_shape()?;
    if [payment.deposit, payment.withdrawal, payment.fee]
        .iter()
        .any(|&amount| amount > MAX_MONEY)
        || (payment.action == Action::Deposit) != (payment.deposit > 0)
        || (payment.action == Action::Withdraw) != (payment.withdrawal > 0)
    {
        return Err("invalid public amounts");
    }
    Ok(())
}

/// Public effects only. This is not a network transaction or a spending-key format.
pub fn encode_statement(payment: &Payment) -> Result<Vec<u8>, &'static str> {
    check_statement(payment)?;
    let mut bytes = MAGIC.to_vec();
    bytes.extend(EXPERIMENT_ID);
    bytes.extend(0_u32.to_le_bytes());
    bytes.extend([
        payment.action as u8,
        payment.nullifiers.len() as u8,
        payment.commitments.len() as u8,
    ]);
    for word in payment.root.values() {
        bytes.extend(word.value().to_le_bytes());
    }
    bytes.extend(payment.occupied.to_le_bytes());
    for amount in [payment.deposit, payment.withdrawal, payment.fee] {
        bytes.extend(amount.to_le_bytes());
    }
    for digest in payment.nullifiers.iter().chain(&payment.commitments) {
        for word in digest.values() {
            bytes.extend(word.value().to_le_bytes());
        }
    }
    bytes.extend((payment.effects.len() as u32).to_le_bytes());
    bytes.extend(&payment.effects);
    Ok(bytes)
}

fn take<const N: usize>(input: &mut &[u8]) -> Result<[u8; N], &'static str> {
    if input.len() < N {
        return Err("truncated public statement");
    }
    let (word, remaining) = input.split_at(N);
    *input = remaining;
    Ok(word.try_into().expect("fixed-width statement field"))
}

fn digest(input: &mut &[u8]) -> Result<Digest, &'static str> {
    let mut words = [BFieldElement::new(0); 5];
    for word in &mut words {
        let value = u64::from_le_bytes(take(input)?);
        if value >= BFieldElement::P {
            return Err("noncanonical public digest");
        }
        *word = BFieldElement::new(value);
    }
    Ok(Digest::new(words))
}

pub fn decode_statement(bytes: &[u8]) -> Result<Payment, &'static str> {
    if bytes.len() > MAX_STATEMENT_BYTES {
        return Err("public statement too large");
    }
    let mut input = bytes;
    if take::<8>(&mut input)? != *MAGIC
        || take::<32>(&mut input)? != EXPERIMENT_ID
        || u32::from_le_bytes(take(&mut input)?) != 0
    {
        return Err("wrong experiment or statement version");
    }
    let [action, inputs, outputs] = take(&mut input)?;
    let action = match action {
        0 => Action::Deposit,
        1 => Action::Transfer,
        2 => Action::Withdraw,
        _ => return Err("unknown payment action"),
    };
    if inputs > 2 || outputs > 2 {
        return Err("invalid public note counts");
    }
    let root = digest(&mut input)?;
    let occupied = u32::from_le_bytes(take(&mut input)?);
    let deposit = u64::from_le_bytes(take(&mut input)?);
    let withdrawal = u64::from_le_bytes(take(&mut input)?);
    let fee = u64::from_le_bytes(take(&mut input)?);
    let nullifiers = (0..inputs)
        .map(|_| digest(&mut input))
        .collect::<Result<_, _>>()?;
    let commitments = (0..outputs)
        .map(|_| digest(&mut input))
        .collect::<Result<_, _>>()?;
    let length = u32::from_le_bytes(take(&mut input)?) as usize;
    if length > 4096 || length != input.len() {
        return Err("invalid public effects length");
    }
    let payment = Payment {
        action,
        root,
        occupied,
        nullifiers,
        commitments,
        deposit,
        withdrawal,
        fee,
        effects: input.to_vec(),
    };
    check_statement(&payment)?;
    Ok(payment)
}

/// Prove only the known public test witnesses, with caller-supplied effects.
pub fn prove_bound_fixture(statement: &[u8]) -> Result<triton_vm::prelude::Proof, &'static str> {
    let payment = decode_statement(statement)?;
    for (fixture, spends, outputs) in crate::payment::public_lifecycle_fixtures()
        .into_iter()
        .chain(std::iter::once(crate::payment::public_payment_fixture()))
    {
        let mut fields = payment.clone();
        fields.effects = fixture.effects.clone();
        if encode_statement(&fields)? == encode_statement(&fixture)? {
            return crate::payment::prove_payment(&payment, &spends, &outputs);
        }
    }
    Err("statement does not use a public fixture witness")
}

/// Verify only the experimental payment relation, not funding or consensus state.
///
/// # Safety
/// Each non-null pointer must reference a readable buffer of its declared length.
/// Buffers must remain valid and immutable for the duration of this call.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_verify_experiment(
    statement: *const u8,
    statement_len: usize,
    proof: *const u8,
    proof_len: usize,
) -> i32 {
    if statement.is_null()
        || proof.is_null()
        || statement_len == 0
        || statement_len > MAX_STATEMENT_BYTES
        || proof_len == 0
        || proof_len > crate::MAX_PROOF_FILE_BYTES
    {
        return 0;
    }
    i32::from(
        std::panic::catch_unwind(|| {
            // Caller guarantees readable, immutable buffers; lengths were bounded above.
            let statement = unsafe { std::slice::from_raw_parts(statement, statement_len) };
            let proof = unsafe { std::slice::from_raw_parts(proof, proof_len) };
            let Ok(payment) = decode_statement(statement) else {
                return false;
            };
            let Ok(proof) = crate::decode_proof_bytes(proof) else {
                return false;
            };
            let Ok(claim) = payment.claim() else {
                return false;
            };
            triton_vm::verify(triton_vm::prelude::Stark::default(), &claim, &proof)
        })
        .unwrap_or(false),
    )
}

/// Fixed-width tree hashing for the experimental node: 0 empty leaf, 1 commitment
/// leaf, 2 internal node. Inputs are canonical field words; failure preserves output.
///
/// # Safety
/// Required input pointers reference five readable u64 words; output references
/// five writable u64 words. Buffers remain valid for the duration of this call.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_tree_hash(
    kind: u8,
    left: *const u64,
    right: *const u64,
    output: *mut u64,
) -> i32 {
    if output.is_null()
        || kind > 2
        || (kind >= 1 && left.is_null())
        || (kind == 2 && right.is_null())
    {
        return 0;
    }
    let result = std::panic::catch_unwind(|| {
        let read = |pointer| {
            // Caller guarantees a readable fixed-width input; copy before writing output.
            let words = unsafe { std::slice::from_raw_parts(pointer, 5) };
            if words.iter().any(|&word| word >= BFieldElement::P) {
                return None;
            }
            Some(Digest::new(std::array::from_fn(|i| {
                BFieldElement::new(words[i])
            })))
        };
        Some(match kind {
            0 => crate::payment::empty_leaf(),
            1 => crate::payment::commitment_leaf(read(left)?),
            2 => crate::payment::node(read(left)?, read(right)?),
            _ => return None,
        })
    });
    let Ok(Some(digest)) = result else {
        return 0;
    };
    // Caller guarantees a writable fixed-width output; failures leave it untouched.
    unsafe {
        std::ptr::copy_nonoverlapping(digest.values().map(|word| word.value()).as_ptr(), output, 5)
    };
    1
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::payment::{public_payment_fixture, MAX_MONEY};
    use triton_vm::prelude::BFieldElement;

    #[test]
    fn tree_hash_bridge_matches_note_tree_and_rejects_noncanonical_words() {
        let hash = |kind, left: [u64; 5], right: [u64; 5]| {
            let mut output = [0; 5];
            assert_eq!(
                unsafe {
                    olc_pqsh_tree_hash(kind, left.as_ptr(), right.as_ptr(), output.as_mut_ptr())
                },
                1
            );
            output
        };
        let mut empty = [[0; 5]; 33];
        empty[0] = hash(0, [0; 5], [0; 5]);
        for level in 0..32 {
            empty[level + 1] = hash(2, empty[level], empty[level]);
        }
        let mut tree = crate::payment::NoteTree::default();
        let words = |digest: Digest| digest.values().map(|word| word.value());
        assert_eq!(empty[32], words(tree.root()));
        let mut branches = [[0; 5]; 32];
        for count in 0..9_u32 {
            let commitment = [u64::from(count + 1); 5];
            let mut current = hash(1, commitment, [0; 5]);
            for (level, branch) in branches.iter_mut().enumerate() {
                if count & (1 << level) == 0 {
                    *branch = current;
                    break;
                }
                current = hash(2, *branch, current);
            }
            tree.append(Digest::new(commitment.map(BFieldElement::new)))
                .unwrap();
            current = empty[0];
            for level in 0..32 {
                current = if (count + 1) & (1 << level) == 0 {
                    hash(2, current, empty[level])
                } else {
                    hash(2, branches[level], current)
                };
            }
            assert_eq!(current, words(tree.root()));
        }
        let mut output = [7; 5];
        let invalid = [BFieldElement::P; 5];
        for kind in [1, 2, 255] {
            assert_eq!(
                unsafe {
                    olc_pqsh_tree_hash(
                        kind,
                        invalid.as_ptr(),
                        invalid.as_ptr(),
                        output.as_mut_ptr(),
                    )
                },
                0
            );
            assert_eq!(output, [7; 5]);
        }
        assert_eq!(
            unsafe {
                olc_pqsh_tree_hash(1, std::ptr::null(), std::ptr::null(), output.as_mut_ptr())
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_tree_hash(0, std::ptr::null(), std::ptr::null(), std::ptr::null_mut())
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_tree_hash(2, invalid.as_ptr(), std::ptr::null(), output.as_mut_ptr())
            },
            0
        );
    }

    #[test]
    fn bound_public_fixture_prover_restricts_witness_fields() {
        let fixture = public_payment_fixture().0;
        let mut bound = fixture.clone();
        bound.effects = b"trusted-node-effects-fixture".to_vec();
        let proof = prove_bound_fixture(&encode_statement(&bound).unwrap()).unwrap();
        assert!(triton_vm::verify(
            triton_vm::prelude::Stark::default(),
            &bound.claim().unwrap(),
            &proof
        ));
        bound.fee += 1;
        assert!(prove_bound_fixture(&encode_statement(&bound).unwrap()).is_err());
        assert!(prove_bound_fixture(&[]).is_err());
    }

    #[test]
    fn bound_lifecycle_fixtures_reject_changed_witness_fields() {
        for (fixture, _, _) in crate::payment::public_lifecycle_fixtures() {
            let statement = encode_statement(&fixture).unwrap();
            assert!(decode_statement(&statement).is_ok());
            for changed in [0, 1, 2, 3, 4] {
                let mut altered = fixture.clone();
                match changed {
                    0 => altered.occupied += 1,
                    1 => altered.fee += 1,
                    2 if !altered.commitments.is_empty() => {
                        altered.commitments[0] = Digest::default()
                    }
                    3 if !altered.nullifiers.is_empty() => {
                        altered.nullifiers[0] = Digest::default()
                    }
                    _ => altered.root = Digest::default(),
                }
                assert!(prove_bound_fixture(&encode_statement(&altered).unwrap()).is_err());
            }
        }
    }

    #[test]
    fn canonical_statement_roundtrip_rejects_malformed_inputs() {
        let payment = public_payment_fixture().0;
        let bytes = encode_statement(&payment).unwrap();
        let decoded = decode_statement(&bytes).unwrap();
        assert_eq!(decoded.claim().unwrap(), payment.claim().unwrap());
        assert_eq!(encode_statement(&decoded).unwrap(), bytes);
        for length in 0..bytes.len() {
            assert!(decode_statement(&bytes[..length]).is_err());
        }
        let mut trailing = bytes.clone();
        trailing.push(0);
        assert!(decode_statement(&trailing).is_err());
        assert!(decode_statement(&vec![0; MAX_STATEMENT_BYTES + 1]).is_err());
        for offset in [0, 8, 40, 44, 45, 46] {
            let mut malformed = bytes.clone();
            malformed[offset] = 255;
            assert!(decode_statement(&malformed).is_err());
        }
        for offset in (47..87).step_by(8).chain((115..275).step_by(8)) {
            let mut malformed = bytes.clone();
            malformed[offset..offset + 8].copy_from_slice(&BFieldElement::P.to_le_bytes());
            assert!(decode_statement(&malformed).is_err());
        }
        for offset in [91, 99, 107] {
            let mut malformed = bytes.clone();
            malformed[offset..offset + 8].copy_from_slice(&(MAX_MONEY + 1).to_le_bytes());
            assert!(decode_statement(&malformed).is_err());
        }
        let mut malformed = bytes.clone();
        malformed[275..279].copy_from_slice(&u32::MAX.to_le_bytes());
        assert!(decode_statement(&malformed).is_err());
        let mut maximum = payment.clone();
        maximum.effects = vec![0; 4096];
        let maximum_bytes = encode_statement(&maximum).unwrap();
        assert_eq!(maximum_bytes.len(), MAX_STATEMENT_BYTES);
        assert_eq!(
            decode_statement(&maximum_bytes).unwrap().effects,
            maximum.effects
        );
        maximum.effects.push(0);
        assert!(encode_statement(&maximum).is_err());
        let mut impossible = payment.clone();
        impossible.deposit = 1;
        assert!(encode_statement(&impossible).is_err());
        impossible = payment.clone();
        impossible.withdrawal = 1;
        assert!(encode_statement(&impossible).is_err());
        impossible = payment;
        impossible.fee = MAX_MONEY + 1;
        assert!(encode_statement(&impossible).is_err());
    }

    #[test]
    fn c_boundary_verifies_native_proof_and_rejects_wrong_statement_or_buffers() {
        let (payment, spends, outputs) = public_payment_fixture();
        let statement = encode_statement(&payment).unwrap();
        let proof = crate::payment::prove_payment(&payment, &spends, &outputs).unwrap();
        let bytes = crate::encode_proof_bytes(&proof);
        let verify = |statement: &[u8], proof: &[u8]| unsafe {
            olc_pqsh_verify_experiment(
                statement.as_ptr(),
                statement.len(),
                proof.as_ptr(),
                proof.len(),
            )
        };
        assert_eq!(verify(&statement, &bytes), 1);
        let mut changed = statement.clone();
        *changed.last_mut().unwrap() ^= 1;
        assert_eq!(verify(&changed, &bytes), 0);
        let mut altered_payment = payment.clone();
        altered_payment.fee += 1;
        assert_eq!(
            verify(&encode_statement(&altered_payment).unwrap(), &bytes),
            0
        );
        changed = statement.clone();
        changed[8] ^= 1;
        assert_eq!(verify(&changed, &bytes), 0);
        changed = statement.clone();
        changed[40] = 1;
        assert_eq!(verify(&changed, &bytes), 0);
        assert_eq!(verify(&statement, &bytes[..bytes.len() - 8]), 0);
        assert_eq!(verify(&statement, &BFieldElement::P.to_le_bytes()), 0);
        assert_eq!(verify(&statement, &[]), 0);
        assert_eq!(verify(&[], &bytes), 0);
        assert_eq!(
            verify(&statement, &vec![0; crate::MAX_PROOF_FILE_BYTES + 1]),
            0
        );
        assert_eq!(verify(&vec![0; MAX_STATEMENT_BYTES + 1], &bytes), 0);
        let (_, _, other_proof) = crate::sample_proof();
        assert_eq!(
            verify(&statement, &crate::encode_proof_bytes(&other_proof)),
            0
        );
        unsafe {
            assert_eq!(
                olc_pqsh_verify_experiment(
                    std::ptr::null(),
                    statement.len(),
                    bytes.as_ptr(),
                    bytes.len(),
                ),
                0
            );
            assert_eq!(
                olc_pqsh_verify_experiment(
                    statement.as_ptr(),
                    statement.len(),
                    std::ptr::null(),
                    bytes.len(),
                ),
                0
            );
            // These lengths exceed the caps and must be rejected before reading.
            assert_eq!(
                olc_pqsh_verify_experiment(
                    statement.as_ptr(),
                    usize::MAX,
                    bytes.as_ptr(),
                    bytes.len(),
                ),
                0
            );
            assert_eq!(
                olc_pqsh_verify_experiment(
                    statement.as_ptr(),
                    statement.len(),
                    bytes.as_ptr(),
                    usize::MAX,
                ),
                0
            );
        }
    }
}
