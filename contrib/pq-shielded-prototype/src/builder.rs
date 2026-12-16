//! Private wallet construction for disposable experiments only; no file or relay API.
use crate::payment::{commitment_leaf, node, Action, Note, Payment, Spend, MAX_MONEY, TREE_DEPTH};
use crate::recovery::{
    Receiver, Recipient, ENVELOPE_BYTES, NOTE_BYTES, RECIPIENT_BYTES, SECRET_BYTES,
};
use triton_vm::prelude::*;
use zeroize::Zeroizing;

pub const MAX_REQUEST_BYTES: usize = 9600;

struct Prepared {
    payment: Payment,
    spends: Vec<Spend>,
    outputs: Vec<Note>,
}

fn take<'a>(input: &mut &'a [u8], count: usize) -> Result<&'a [u8], &'static str> {
    if input.len() < count {
        return Err("truncated private request");
    }
    let (value, remaining) = input.split_at(count);
    *input = remaining;
    Ok(value)
}

fn read_u64(input: &mut &[u8]) -> Result<u64, &'static str> {
    Ok(u64::from_le_bytes(take(input, 8)?.try_into().unwrap()))
}

fn read_u32(input: &mut &[u8]) -> Result<u32, &'static str> {
    Ok(u32::from_le_bytes(take(input, 4)?.try_into().unwrap()))
}

fn read_digest(input: &mut &[u8]) -> Result<Digest, &'static str> {
    let mut words = [BFieldElement::new(0); 5];
    for word in &mut words {
        let value = read_u64(input)?;
        if value >= BFieldElement::P {
            return Err("noncanonical private request digest");
        }
        *word = BFieldElement::new(value);
    }
    Ok(Digest::new(words))
}

fn bounded_sum(values: impl IntoIterator<Item = u64>) -> Result<u64, &'static str> {
    values.into_iter().try_fold(0_u64, |total, value| {
        total
            .checked_add(value)
            .filter(|&sum| sum <= MAX_MONEY)
            .ok_or("private payment amount overflow")
    })
}

fn prepare_request(bytes: &[u8]) -> Result<Prepared, &'static str> {
    if bytes.len() > MAX_REQUEST_BYTES {
        return Err("private request too large");
    }
    let mut input = bytes;
    if take(&mut input, 8)? != b"OLCSHW00" {
        return Err("unknown private request version");
    }
    let action = match take(&mut input, 1)?[0] {
        0 => Action::Deposit,
        1 => Action::Transfer,
        2 => Action::Withdraw,
        _ => return Err("unknown private payment action"),
    };
    let root = read_digest(&mut input)?;
    let occupied = read_u32(&mut input)?;
    let deposit = read_u64(&mut input)?;
    let withdrawal = read_u64(&mut input)?;
    let fee = read_u64(&mut input)?;
    if [deposit, withdrawal, fee]
        .iter()
        .any(|&value| value > MAX_MONEY)
        || (action == Action::Deposit) != (deposit > 0)
        || (action == Action::Withdraw) != (withdrawal > 0)
    {
        return Err("invalid private payment amounts");
    }
    let effects_len = read_u32(&mut input)? as usize;
    if effects_len > 4096 {
        return Err("base effects too large");
    }
    let effects = take(&mut input, effects_len)?.to_vec();
    let input_count = take(&mut input, 1)?[0] as usize;
    if input_count > 2 {
        return Err("too many private inputs");
    }
    let mut spends = Vec::with_capacity(input_count);
    let mut nullifiers = Vec::with_capacity(input_count);
    for _ in 0..input_count {
        let receiver = Receiver::from_secret_bytes(take(&mut input, SECRET_BYTES)?)?;
        let note = take(&mut input, NOTE_BYTES)?;
        let index = read_u32(&mut input)?;
        if index >= occupied {
            return Err("unoccupied private input");
        }
        let mut path = [Digest::default(); TREE_DEPTH];
        for sibling in &mut path {
            *sibling = read_digest(&mut input)?;
        }
        let spend = receiver.spend_recovered(note, index, path)?;
        let mut leaf = commitment_leaf(spend.note.commitment());
        for (level, sibling) in path.iter().enumerate() {
            leaf = if (index >> level) & 1 == 0 {
                node(leaf, *sibling)
            } else {
                node(*sibling, leaf)
            };
        }
        if leaf != root {
            return Err("private input membership mismatch");
        }
        let nullifier = spend.note.nullifier(spend.secret);
        if nullifiers.contains(&nullifier) {
            return Err("duplicate private input");
        }
        nullifiers.push(nullifier);
        spends.push(spend);
    }
    let output_count = take(&mut input, 1)?[0] as usize;
    if output_count > 2 || 8 + effects_len + output_count * ENVELOPE_BYTES > 4096 {
        return Err("too many outputs or encrypted effects too large");
    }
    let mut outputs = Vec::with_capacity(output_count);
    let mut recipients = Vec::with_capacity(output_count);
    for _ in 0..output_count {
        let recipient = Recipient::from_bytes(take(&mut input, RECIPIENT_BYTES)?)?;
        let value = read_u64(&mut input)?;
        if !(1..=MAX_MONEY).contains(&value) {
            return Err("invalid private output amount");
        }
        outputs.push(Note {
            value,
            randomness: rand::random(),
            owner_lock: recipient.owner_lock,
        });
        recipients.push(recipient);
    }
    if !input.is_empty() {
        return Err("trailing private request bytes");
    }
    let available = bounded_sum(spends.iter().map(|spend| spend.note.value).chain([deposit]))?;
    let required = bounded_sum(
        outputs
            .iter()
            .map(|note| note.value)
            .chain([withdrawal, fee]),
    )?;
    if available != required {
        return Err("private payment does not conserve value");
    }
    let commitments: Vec<_> = outputs.iter().map(Note::commitment).collect();
    if commitments.len() == 2 && commitments[0] == commitments[1] {
        return Err("duplicate private output commitment");
    }
    let mut payment = Payment {
        action,
        root,
        occupied,
        nullifiers,
        commitments,
        deposit,
        withdrawal,
        fee,
        effects,
    };
    crate::ffi::encode_statement(&payment)?;
    crate::payment::encrypt_outputs(&mut payment, &outputs, &recipients)?;
    Ok(Prepared {
        payment,
        spends,
        outputs,
    })
}

/// Expensive synchronous construction; callers must serialize work and use a worker.
/// The returned bytes are public; original caller-owned witness buffers need clearing.
pub fn prove_request(bytes: &[u8]) -> Result<(Vec<u8>, Vec<u8>), &'static str> {
    if bytes.len() > MAX_REQUEST_BYTES {
        return Err("private request too large");
    }
    let copy = Zeroizing::new(bytes.to_vec());
    let prepared = prepare_request(&copy)?;
    let proof =
        crate::payment::prove_payment(&prepared.payment, &prepared.spends, &prepared.outputs)?;
    let proof_bytes = crate::encode_proof_bytes(&proof);
    if proof_bytes.is_empty() || proof_bytes.len() > crate::MAX_PROOF_FILE_BYTES {
        return Err("generated proof exceeds bounded encoding");
    }
    if !triton_vm::verify(crate::payment::payment_parameters(), &prepared.payment.claim()?, &proof) {
        return Err("generated payment proof failed verification");
    }
    Ok((
        crate::ffi::encode_statement(&prepared.payment)?,
        proof_bytes,
    ))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::payment::{Action, NoteTree, Pool, MAX_MONEY, TREE_DEPTH};
    use crate::recovery::{encode_recovered_note, recover_outputs, Receiver};
    use zeroize::Zeroizing;

    fn digest(bytes: &mut Vec<u8>, value: Digest) {
        for word in value.values() {
            bytes.extend(word.value().to_le_bytes());
        }
    }

    fn request(
        action: Action,
        tree: &NoteTree,
        amounts: [u64; 3],
        inputs: &[(&Receiver, &Note, u32)],
        outputs: &[(&Receiver, u64)],
        effects: &[u8],
    ) -> Zeroizing<Vec<u8>> {
        let mut bytes = Zeroizing::new(b"OLCSHW00".to_vec());
        bytes.push(action as u8);
        digest(&mut bytes, tree.root());
        bytes.extend(tree.count().to_le_bytes());
        for amount in amounts {
            bytes.extend(amount.to_le_bytes());
        }
        bytes.extend((effects.len() as u32).to_le_bytes());
        bytes.extend(effects);
        bytes.push(inputs.len() as u8);
        for &(receiver, note, index) in inputs {
            bytes.extend(receiver.secret_bytes().iter());
            bytes.extend(encode_recovered_note(note).iter());
            bytes.extend(index.to_le_bytes());
            for sibling in tree.path(index).unwrap() {
                digest(&mut bytes, sibling);
            }
        }
        bytes.push(outputs.len() as u8);
        for &(receiver, amount) in outputs {
            bytes.extend(receiver.recipient_bytes());
            bytes.extend(amount.to_le_bytes());
        }
        bytes
    }

    fn prove_abi(bytes: &[u8]) -> (Payment, Vec<u8>) {
        let _test = crate::ffi::PROVE_ABI_TEST_LOCK.lock().unwrap();
        let mut statement = vec![0x52; crate::ffi::MAX_STATEMENT_BYTES];
        let mut proof = vec![0x63; crate::MAX_PROOF_FILE_BYTES];
        let mut statement_len = usize::MAX;
        let mut proof_len = usize::MAX;
        let result = unsafe {
            crate::ffi::olc_pqsh_prove_payment(
                bytes.as_ptr(),
                bytes.len(),
                statement.as_mut_ptr(),
                statement.len(),
                &mut statement_len,
                proof.as_mut_ptr(),
                proof.len(),
                &mut proof_len,
            )
        };
        assert_eq!(result, 1);
        assert!((1..=statement.len()).contains(&statement_len));
        assert!((1..=proof.len()).contains(&proof_len));
        assert!(statement[statement_len..].iter().all(|&byte| byte == 0x52));
        assert!(proof[proof_len..].iter().all(|&byte| byte == 0x63));
        statement.truncate(statement_len);
        proof.truncate(proof_len);
        assert_eq!(
            unsafe {
                crate::ffi::olc_pqsh_verify_experiment(
                    statement.as_ptr(),
                    statement.len(),
                    proof.as_ptr(),
                    proof.len(),
                )
            },
            1
        );
        (crate::ffi::decode_statement(&statement).unwrap(), proof)
    }

    #[test]
    fn private_abi_lifecycle_spends_notes_with_restored_receivers() {
        let alice = Receiver::generate();
        let alice_backup = alice.secret_bytes();
        let bob = Receiver::generate();
        let bob_backup = bob.secret_bytes();
        let mut pool = Pool::default();
        let (deposit, proof) = prove_abi(&request(
            Action::Deposit,
            pool.tree(),
            [101, 0, 1],
            &[],
            &[(&alice, 100)],
            b"fake-funding-binding",
        ));
        pool.apply(&deposit, &proof).unwrap();
        drop(alice);
        let alice = Receiver::from_secret_bytes(&alice_backup[..]).unwrap();
        let note = recover_outputs(&deposit, &[(0, &alice)]).unwrap().remove(0);
        let (transfer, proof) = prove_abi(&request(
            Action::Transfer,
            pool.tree(),
            [0, 0, 1],
            &[(&alice, &note, 0)],
            &[(&bob, 90), (&alice, 9)],
            b"fake-transfer-binding",
        ));
        let mut tampered = transfer.clone();
        *tampered.effects.last_mut().unwrap() ^= 1;
        let before = pool.clone();
        assert!(pool.apply(&tampered, &proof).is_err());
        assert!(pool == before);
        pool.apply(&transfer, &proof).unwrap();
        assert!(pool.apply(&transfer, &proof).is_err());
        drop(bob);
        let bob = Receiver::from_secret_bytes(&bob_backup[..]).unwrap();
        let notes = recover_outputs(&transfer, &[(0, &bob), (1, &alice)]).unwrap();
        assert_eq!([notes[0].value, notes[1].value], [90, 9]);
        let (withdrawal, proof) = prove_abi(&request(
            Action::Withdraw,
            pool.tree(),
            [0, 89, 1],
            &[(&bob, &notes[0], 1)],
            &[],
            b"fake-withdrawal-binding",
        ));
        pool.apply(&withdrawal, &proof).unwrap();
        assert_eq!(pool.balance(), 9);
        assert_eq!(pool.tree().count(), 3);
    }

    #[test]
    fn prepares_fresh_owned_deposit_and_authenticated_recovery() {
        let receiver = Receiver::generate();
        let tree = NoteTree::default();
        let bytes = request(
            Action::Deposit,
            &tree,
            [101, 0, 1],
            &[],
            &[(&receiver, 100)],
            b"base",
        );
        let prepared = prepare_request(&bytes).unwrap();
        assert!(prepared.spends.is_empty());
        assert_eq!(prepared.outputs.len(), 1);
        let recovered = recover_outputs(&prepared.payment, &[(0, &receiver)]).unwrap();
        assert_eq!(recovered[0].value, 100);
        assert_eq!(recovered[0].commitment(), prepared.outputs[0].commitment());
        let second = prepare_request(&bytes).unwrap();
        assert_ne!(prepared.payment.commitments, second.payment.commitments);
        assert_ne!(prepared.payment.effects, second.payment.effects);
        assert_eq!(
            crate::ffi::decode_statement(&crate::ffi::encode_statement(&prepared.payment).unwrap())
                .unwrap()
                .commitments,
            prepared.payment.commitments
        );
    }

    #[test]
    fn prepares_owned_transfer_change_and_empty_output_withdrawal() {
        let alice = Receiver::generate();
        let bob = Receiver::generate();
        let note = Note {
            value: 100,
            randomness: rand::random(),
            owner_lock: alice.recipient().owner_lock,
        };
        let mut tree = NoteTree::default();
        tree.append(note.commitment()).unwrap();
        let bytes = request(
            Action::Transfer,
            &tree,
            [0, 0, 1],
            &[(&alice, &note, 0)],
            &[(&bob, 90), (&alice, 9)],
            b"transfer",
        );
        let prepared = prepare_request(&bytes).unwrap();
        assert_eq!(
            prepared.payment.nullifiers,
            vec![note.nullifier(prepared.spends[0].secret)]
        );
        let notes = recover_outputs(&prepared.payment, &[(0, &bob), (1, &alice)]).unwrap();
        assert_eq!([notes[0].value, notes[1].value], [90, 9]);
        let bytes = request(
            Action::Withdraw,
            &tree,
            [0, 99, 1],
            &[(&alice, &note, 0)],
            &[],
            b"withdraw",
        );
        let prepared = prepare_request(&bytes).unwrap();
        assert!(prepared.outputs.is_empty());
        assert!(recover_outputs(&prepared.payment, &[]).unwrap().is_empty());
    }

    #[test]
    fn rejects_wrong_owner_membership_duplicates_and_conservation() {
        let alice = Receiver::generate();
        let bob = Receiver::generate();
        let note = Note {
            value: 100,
            randomness: rand::random(),
            owner_lock: alice.recipient().owner_lock,
        };
        let mut tree = NoteTree::default();
        tree.append(note.commitment()).unwrap();
        assert!(prepare_request(&request(
            Action::Transfer,
            &tree,
            [0, 0, 1],
            &[(&bob, &note, 0)],
            &[(&bob, 99)],
            b""
        ))
        .is_err());
        assert!(prepare_request(&request(
            Action::Transfer,
            &tree,
            [0, 0, 1],
            &[(&alice, &note, 0), (&alice, &note, 0)],
            &[(&bob, 199)],
            b""
        ))
        .is_err());
        for amounts in [
            [0, 0, 0],
            [1, 0, 1],
            [0, 1, 1],
            [0, 0, MAX_MONEY + 1],
            [0, 0, u64::MAX],
        ] {
            assert!(prepare_request(&request(
                Action::Transfer,
                &tree,
                amounts,
                &[(&alice, &note, 0)],
                &[(&bob, 99)],
                b""
            ))
            .is_err());
        }
        let good = request(
            Action::Transfer,
            &tree,
            [0, 0, 1],
            &[(&alice, &note, 0)],
            &[(&bob, 99)],
            b"",
        );
        assert!(prepare_request(&good).is_ok());
        // Fixed empty base: input starts at byte 82; index at 274; path at 278.
        for offset in [9, 49, 274, 278, 278 + (TREE_DEPTH - 1) * 40] {
            let mut bad = good.clone();
            bad[offset] ^= 1;
            assert!(prepare_request(&bad).is_err(), "offset {offset}");
        }
    }

    #[test]
    fn rejects_noncanonical_private_requests_and_effect_budgets() {
        let receiver = Receiver::generate();
        let tree = NoteTree::default();
        let good = request(
            Action::Deposit,
            &tree,
            [101, 0, 1],
            &[],
            &[(&receiver, 100)],
            b"",
        );
        assert!(prepare_request(&good).is_ok());
        for length in [0, 7, 81, good.len() - 1] {
            assert!(prepare_request(&good[..length]).is_err());
        }
        let mut bad = good.clone();
        bad.push(0);
        assert!(prepare_request(&bad).is_err());
        assert!(prepare_request(&vec![0; MAX_REQUEST_BYTES + 1]).is_err());
        for offset in [0, 8, 81, 82] {
            let mut bad = good.clone();
            bad[offset] = 3;
            assert!(prepare_request(&bad).is_err(), "offset {offset}");
        }
        for offset in [9, 83] {
            let mut bad = good.clone();
            bad[offset..offset + 8].copy_from_slice(&BFieldElement::P.to_le_bytes());
            assert!(prepare_request(&bad).is_err(), "noncanonical at {offset}");
        }
        let mut bad = good.clone();
        bad[123..125].fill(0xff); // Noncanonical ML-KEM public-key coefficient.
        assert!(prepare_request(&bad).is_err());
        for value in [0, 101, MAX_MONEY + 1, u64::MAX] {
            assert!(prepare_request(&request(
                Action::Deposit,
                &tree,
                [101, 0, 1],
                &[],
                &[(&receiver, value)],
                b""
            ))
            .is_err());
        }
        let exact = vec![0; 4096 - 8 - crate::recovery::ENVELOPE_BYTES];
        let prepared = prepare_request(&request(
            Action::Deposit,
            &tree,
            [101, 0, 1],
            &[],
            &[(&receiver, 100)],
            &exact,
        ))
        .unwrap();
        assert_eq!(prepared.payment.effects.len(), 4096);
        assert!(prepare_request(&request(
            Action::Deposit,
            &tree,
            [101, 0, 1],
            &[],
            &[(&receiver, 100)],
            &vec![0; exact.len() + 1]
        ))
        .is_err());
        let two = vec![0; 4096 - 8 - 2 * crate::recovery::ENVELOPE_BYTES];
        assert!(prepare_request(&request(
            Action::Deposit,
            &tree,
            [101, 0, 1],
            &[],
            &[(&receiver, 90), (&receiver, 10)],
            &two
        ))
        .is_ok());
        assert!(prepare_request(&request(
            Action::Deposit,
            &tree,
            [101, 0, 1],
            &[],
            &[(&receiver, 90), (&receiver, 10)],
            &vec![0; two.len() + 1]
        ))
        .is_err());
    }
}
