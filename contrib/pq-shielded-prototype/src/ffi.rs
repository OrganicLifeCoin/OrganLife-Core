//! Bounded public statement bridge for the offline experiment only.
use crate::payment::{Action, Payment, EXPERIMENT_ID, MAX_MONEY};
use triton_vm::prelude::{BFieldElement, Digest};

const MAGIC: &[u8; 8] = b"OLCSHLD0";
pub const MAX_STATEMENT_BYTES: usize = 119 + 4 * 40 + 4096;
pub const RECEIVER_SECRET_BYTES: usize = crate::recovery::SECRET_BYTES;
pub const RECEIVER_BYTES: usize = crate::recovery::RECIPIENT_BYTES;
pub const NOTE_BYTES: usize = crate::recovery::NOTE_BYTES;
pub const NOTE_INFO_BYTES: usize = crate::recovery::NOTE_INFO_BYTES;
pub const MAX_REQUEST_BYTES: usize = crate::builder::MAX_REQUEST_BYTES;

// Tests sharing the process-wide nonblocking FFI must not manufacture
// contention for each other. The busy test still holds the real lock.
#[cfg(test)]
pub(crate) static PROVE_ABI_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
static PROVE_REQUEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

/// Validate the canonical owner lock and ML-KEM public key.
///
/// # Safety
/// The caller supplies a readable buffer of the declared length.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_receiver_valid(data: *const u8, len: usize) -> i32 {
    if data.is_null() || len != RECEIVER_BYTES {
        return 0;
    }
    std::panic::catch_unwind(|| {
        let bytes = unsafe { std::slice::from_raw_parts(data, len) };
        i32::from(crate::recovery::Recipient::from_bytes(bytes).is_ok())
    })
    .unwrap_or(0)
}

/// Generate a recoverable receiver secret and its fixed public tuple.
///
/// # Safety
/// Each pointer must reference a buffer of the declared exact length. Buffers
/// must be valid and non-overlapping for the duration of the call.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_receiver_generate(
    secret: *mut u8,
    secret_len: usize,
    recipient: *mut u8,
    recipient_len: usize,
) -> i32 {
    if secret.is_null()
        || recipient.is_null()
        || secret_len != RECEIVER_SECRET_BYTES
        || recipient_len != RECEIVER_BYTES
    {
        return 0;
    }
    let generated = std::panic::catch_unwind(|| {
        let receiver = crate::recovery::Receiver::generate();
        (receiver.secret_bytes(), receiver.recipient_bytes())
    });
    let Ok((secret_bytes, recipient_bytes)) = generated else {
        return 0;
    };
    // Caller guarantees valid, non-overlapping writable output buffers.
    unsafe {
        std::ptr::copy_nonoverlapping(secret_bytes.as_ptr(), secret, RECEIVER_SECRET_BYTES);
        std::ptr::copy_nonoverlapping(recipient_bytes.as_ptr(), recipient, RECEIVER_BYTES);
    }
    1
}

/// Derive the public receiver tuple from its fixed secret serialization.
///
/// # Safety
/// Input and output pointers must reference buffers of the declared exact
/// lengths, remain valid for this call, and not overlap.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_receiver_public(
    secret: *const u8,
    secret_len: usize,
    recipient: *mut u8,
    recipient_len: usize,
) -> i32 {
    if secret.is_null()
        || recipient.is_null()
        || secret_len != RECEIVER_SECRET_BYTES
        || recipient_len != RECEIVER_BYTES
    {
        return 0;
    }
    let derived = std::panic::catch_unwind(|| {
        // Caller guarantees a readable fixed-width input buffer.
        let bytes = unsafe { std::slice::from_raw_parts(secret, secret_len) };
        crate::recovery::Receiver::from_secret_bytes(bytes)
            .map(|receiver| receiver.recipient_bytes())
    });
    let Ok(Ok(recipient_bytes)) = derived else {
        return 0;
    };
    // Caller guarantees a valid writable output buffer.
    unsafe { std::ptr::copy_nonoverlapping(recipient_bytes.as_ptr(), recipient, RECEIVER_BYTES) };
    1
}

/// Recover one wallet note from a canonical public statement and exact index.
/// This does not verify the payment proof or authorize spending.
///
/// # Safety
/// Input and output pointers must reference valid buffers of the declared
/// lengths, remain valid for this call, and not overlap.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_recover_output(
    secret: *const u8,
    secret_len: usize,
    statement: *const u8,
    statement_len: usize,
    index: u32,
    note: *mut u8,
    note_len: usize,
) -> i32 {
    if secret.is_null()
        || statement.is_null()
        || note.is_null()
        || secret_len != RECEIVER_SECRET_BYTES
        || statement_len == 0
        || statement_len > MAX_STATEMENT_BYTES
        || note_len != NOTE_BYTES
    {
        return 0;
    }
    let recovered = std::panic::catch_unwind(|| {
        // Caller guarantees readable fixed-width secret and bounded statement buffers.
        let secret_bytes = unsafe { std::slice::from_raw_parts(secret, secret_len) };
        let statement_bytes = unsafe { std::slice::from_raw_parts(statement, statement_len) };
        let receiver = crate::recovery::Receiver::from_secret_bytes(secret_bytes).ok()?;
        let payment = decode_statement(statement_bytes).ok()?;
        let notes = crate::recovery::recover_outputs(&payment, &[(index, &receiver)]).ok()?;
        if notes.len() != 1 {
            return None;
        }
        Some(crate::recovery::encode_recovered_note(&notes[0]))
    });
    let Ok(Some(note_bytes)) = recovered else {
        return 0;
    };
    // Caller guarantees a valid writable output buffer.
    unsafe { std::ptr::copy_nonoverlapping(note_bytes.as_ptr(), note, NOTE_BYTES) };
    1
}

/// Derive confidential wallet metadata from a canonical note owned by the receiver.
///
/// # Safety
/// All pointers must reference valid buffers of the declared exact lengths for
/// the duration of the call. The buffers must not overlap.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_note_info(
    secret: *const u8,
    secret_len: usize,
    note: *const u8,
    note_len: usize,
    info: *mut u8,
    info_len: usize,
) -> i32 {
    if secret.is_null()
        || note.is_null()
        || info.is_null()
        || secret_len != RECEIVER_SECRET_BYTES
        || note_len != NOTE_BYTES
        || info_len != NOTE_INFO_BYTES
    {
        return 0;
    }
    let result = std::panic::catch_unwind(|| {
        // Caller guarantees readable exact-width input buffers.
        let secret_bytes = unsafe { std::slice::from_raw_parts(secret, secret_len) };
        let note_bytes = unsafe { std::slice::from_raw_parts(note, note_len) };
        let secret_copy =
            zeroize::Zeroizing::new(<[u8; RECEIVER_SECRET_BYTES]>::try_from(secret_bytes).ok()?);
        let note_copy = zeroize::Zeroizing::new(<[u8; NOTE_BYTES]>::try_from(note_bytes).ok()?);
        let receiver = crate::recovery::Receiver::from_secret_bytes(&secret_copy[..]).ok()?;
        crate::recovery::note_info(&receiver, &note_copy[..]).ok()
    });
    let Ok(Some(info_bytes)) = result else {
        return 0;
    };
    // Caller guarantees a valid, writable, non-overlapping output buffer.
    unsafe { std::ptr::copy_nonoverlapping(info_bytes.as_ptr(), info, NOTE_INFO_BYTES) };
    1
}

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

/// Build a locally verified bounded proof for the offline experiment.
///
/// # Safety
/// All pointers must reference valid, aligned buffers of their declared sizes
/// for the duration of the call. Buffers must not overlap, and the request must
/// remain readable and immutable throughout the call.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_prove_payment(
    request: *const u8,
    request_len: usize,
    statement: *mut u8,
    statement_capacity: usize,
    statement_len: *mut usize,
    proof: *mut u8,
    proof_capacity: usize,
    proof_len: *mut usize,
) -> i32 {
    if request.is_null()
        || request_len == 0
        || request_len > MAX_REQUEST_BYTES
        || statement.is_null()
        || statement_capacity != MAX_STATEMENT_BYTES
        || statement_len.is_null()
        || proof.is_null()
        || proof_capacity != crate::MAX_PROOF_FILE_BYTES
        || proof_len.is_null()
    {
        return 0;
    }
    let Ok(_guard) = PROVE_REQUEST_LOCK.try_lock() else {
        return 0;
    };
    let built = std::panic::catch_unwind(|| {
        // Caller guarantees a readable bounded request. The builder makes the
        // zeroizing private copy before parsing.
        let bytes = unsafe { std::slice::from_raw_parts(request, request_len) };
        crate::builder::prove_request(bytes)
    });
    let Ok(Ok((public_statement, proof_bytes))) = built else {
        return 0;
    };
    if public_statement.is_empty()
        || public_statement.len() > MAX_STATEMENT_BYTES
        || proof_bytes.is_empty()
        || proof_bytes.len() > crate::MAX_PROOF_FILE_BYTES
    {
        return 0;
    }
    // The caller guarantees valid, aligned, non-overlapping output buffers.
    unsafe {
        std::ptr::copy_nonoverlapping(public_statement.as_ptr(), statement, public_statement.len());
        std::ptr::copy_nonoverlapping(proof_bytes.as_ptr(), proof, proof_bytes.len());
        *statement_len = public_statement.len();
        *proof_len = proof_bytes.len();
    }
    1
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
            triton_vm::verify(crate::payment::payment_parameters(), &claim, &proof)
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
    use crate::payment::{public_lifecycle_fixtures, public_payment_fixture, Note, MAX_MONEY};
    use crate::recovery::{encode_recovered_note, recover, seal, Receiver};
    use triton_vm::prelude::BFieldElement;

    fn prove_payment_abi(
        request: &[u8],
        statement: &mut [u8],
        statement_capacity: usize,
        statement_len: &mut usize,
        proof: &mut [u8],
        proof_capacity: usize,
        proof_len: &mut usize,
    ) -> i32 {
        unsafe {
            olc_pqsh_prove_payment(
                request.as_ptr(),
                request.len(),
                statement.as_mut_ptr(),
                statement_capacity,
                statement_len,
                proof.as_mut_ptr(),
                proof_capacity,
                proof_len,
            )
        }
    }

    fn valid_private_deposit_request() -> Vec<u8> {
        let receiver = Receiver::generate();
        let mut bytes = b"OLCSHW00".to_vec();
        bytes.push(0); // Deposit; a canonical offline root and occupied count.
        bytes.extend([0_u8; 44]);
        for amount in [101_u64, 0, 1] {
            bytes.extend(amount.to_le_bytes());
        }
        bytes.extend(0_u32.to_le_bytes());
        bytes.extend([0, 1]); // No private inputs, one private output.
        bytes.extend(receiver.recipient_bytes());
        bytes.extend(100_u64.to_le_bytes());
        bytes
    }

    #[test]
    fn prove_payment_abi_rejects_null_empty_and_oversized_request_without_writes() {
        let _test = PROVE_ABI_TEST_LOCK.lock().unwrap();
        let request = vec![0x41; crate::builder::MAX_REQUEST_BYTES + 1];
        let mut statement = vec![0x52; MAX_STATEMENT_BYTES];
        let mut proof = vec![0x63; crate::MAX_PROOF_FILE_BYTES];
        let mut statement_len = 0x1234;
        let mut proof_len = 0x5678;
        let original_statement = statement.clone();
        let original_proof = proof.clone();

        let valid_request = valid_private_deposit_request();
        let call = |request: *const u8,
                    request_len: usize,
                    statement: &mut [u8],
                    statement_len: &mut usize,
                    proof: &mut [u8],
                    proof_len: &mut usize| unsafe {
            olc_pqsh_prove_payment(
                request,
                request_len,
                statement.as_mut_ptr(),
                statement.len(),
                statement_len,
                proof.as_mut_ptr(),
                proof.len(),
                proof_len,
            )
        };
        let call_with_pointers = |request: *const u8,
                                  statement: *mut u8,
                                  statement_len: *mut usize,
                                  proof: *mut u8,
                                  proof_len: *mut usize| unsafe {
            olc_pqsh_prove_payment(
                request,
                valid_request.len(),
                statement,
                MAX_STATEMENT_BYTES,
                statement_len,
                proof,
                crate::MAX_PROOF_FILE_BYTES,
                proof_len,
            )
        };

        assert_eq!(
            call(
                std::ptr::null(),
                1,
                &mut statement,
                &mut statement_len,
                &mut proof,
                &mut proof_len,
            ),
            0
        );
        assert_eq!(
            call(
                request.as_ptr(),
                0,
                &mut statement,
                &mut statement_len,
                &mut proof,
                &mut proof_len,
            ),
            0
        );
        for (request, statement, statement_len_ptr, proof_ptr, proof_len_ptr) in [
            (
                valid_request.as_ptr(),
                std::ptr::null_mut(),
                &mut statement_len as *mut usize,
                proof.as_mut_ptr(),
                &mut proof_len as *mut usize,
            ),
            (
                valid_request.as_ptr(),
                statement.as_mut_ptr(),
                std::ptr::null_mut(),
                proof.as_mut_ptr(),
                &mut proof_len as *mut usize,
            ),
            (
                valid_request.as_ptr(),
                statement.as_mut_ptr(),
                &mut statement_len as *mut usize,
                std::ptr::null_mut(),
                &mut proof_len as *mut usize,
            ),
            (
                valid_request.as_ptr(),
                statement.as_mut_ptr(),
                &mut statement_len as *mut usize,
                proof.as_mut_ptr(),
                std::ptr::null_mut(),
            ),
        ] {
            assert_eq!(
                call_with_pointers(
                    request,
                    statement,
                    statement_len_ptr,
                    proof_ptr,
                    proof_len_ptr
                ),
                0
            );
        }
        // The ABI must reject from the length before attempting to read input.
        assert_eq!(
            call(
                request.as_ptr(),
                request.len(),
                &mut statement,
                &mut statement_len,
                &mut proof,
                &mut proof_len,
            ),
            0
        );
        assert_eq!(statement, original_statement);
        assert_eq!(proof, original_proof);
        assert_eq!(statement_len, 0x1234);
        assert_eq!(proof_len, 0x5678);
    }

    #[test]
    fn prove_payment_abi_requires_exact_capacities_without_writes() {
        let _test = PROVE_ABI_TEST_LOCK.lock().unwrap();
        let request = valid_private_deposit_request();
        for (statement_capacity, proof_capacity, statement_backing, proof_backing) in [
            (
                MAX_STATEMENT_BYTES - 1,
                crate::MAX_PROOF_FILE_BYTES,
                MAX_STATEMENT_BYTES,
                crate::MAX_PROOF_FILE_BYTES,
            ),
            (
                MAX_STATEMENT_BYTES + 1,
                crate::MAX_PROOF_FILE_BYTES,
                MAX_STATEMENT_BYTES + 1,
                crate::MAX_PROOF_FILE_BYTES,
            ),
            (
                MAX_STATEMENT_BYTES,
                crate::MAX_PROOF_FILE_BYTES - 1,
                MAX_STATEMENT_BYTES,
                crate::MAX_PROOF_FILE_BYTES,
            ),
            (
                MAX_STATEMENT_BYTES,
                crate::MAX_PROOF_FILE_BYTES + 1,
                MAX_STATEMENT_BYTES,
                crate::MAX_PROOF_FILE_BYTES + 1,
            ),
        ] {
            let mut statement = vec![0x52; statement_backing];
            let mut proof = vec![0x63; proof_backing];
            let original_statement = statement.clone();
            let original_proof = proof.clone();
            let mut statement_len = 0x1234;
            let mut proof_len = 0x5678;
            assert_eq!(
                prove_payment_abi(
                    &request,
                    &mut statement,
                    statement_capacity,
                    &mut statement_len,
                    &mut proof,
                    proof_capacity,
                    &mut proof_len,
                ),
                0
            );
            assert_eq!(statement, original_statement);
            assert_eq!(proof, original_proof);
            assert_eq!(statement_len, 0x1234);
            assert_eq!(proof_len, 0x5678);
        }
    }

    #[test]
    fn prove_payment_abi_malformed_request_preserves_output_and_length_markers() {
        let _test = PROVE_ABI_TEST_LOCK.lock().unwrap();
        let request = [0x41];
        let mut statement = vec![0x52; MAX_STATEMENT_BYTES];
        let mut proof = vec![0x63; crate::MAX_PROOF_FILE_BYTES];
        let original_statement = statement.clone();
        let original_proof = proof.clone();
        let mut statement_len = 0x1234;
        let mut proof_len = 0x5678;

        assert_eq!(
            prove_payment_abi(
                &request,
                &mut statement,
                MAX_STATEMENT_BYTES,
                &mut statement_len,
                &mut proof,
                crate::MAX_PROOF_FILE_BYTES,
                &mut proof_len,
            ),
            0
        );
        assert_eq!(statement, original_statement);
        assert_eq!(proof, original_proof);
        assert_eq!(statement_len, 0x1234);
        assert_eq!(proof_len, 0x5678);
    }

    #[test]
    fn prove_payment_abi_rejects_busy_prover_without_writes() {
        let _test = PROVE_ABI_TEST_LOCK.lock().unwrap();
        let _guard = PROVE_REQUEST_LOCK.lock().unwrap();
        let request = valid_private_deposit_request();
        let mut statement = vec![0x52; MAX_STATEMENT_BYTES];
        let mut proof = vec![0x63; crate::MAX_PROOF_FILE_BYTES];
        let original_statement = statement.clone();
        let original_proof = proof.clone();
        let mut statement_len = 0x1234;
        let mut proof_len = 0x5678;

        assert_eq!(
            prove_payment_abi(
                &request,
                &mut statement,
                MAX_STATEMENT_BYTES,
                &mut statement_len,
                &mut proof,
                crate::MAX_PROOF_FILE_BYTES,
                &mut proof_len,
            ),
            0
        );
        assert_eq!(statement, original_statement);
        assert_eq!(proof, original_proof);
        assert_eq!(statement_len, 0x1234);
        assert_eq!(proof_len, 0x5678);
    }

    #[test]
    fn receiver_generate_and_derive_preserve_fixed_tuple() {
        let mut secret = [0xa5; RECEIVER_SECRET_BYTES];
        let mut recipient = [0x5a; RECEIVER_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_generate(
                    secret.as_mut_ptr(),
                    secret.len(),
                    recipient.as_mut_ptr(),
                    recipient.len(),
                )
            },
            1
        );
        assert_ne!(secret, [0xa5; RECEIVER_SECRET_BYTES]);
        assert_ne!(recipient, [0x5a; RECEIVER_BYTES]);

        let mut derived = [0; RECEIVER_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_public(
                    secret.as_ptr(),
                    secret.len(),
                    derived.as_mut_ptr(),
                    derived.len(),
                )
            },
            1
        );
        assert_eq!(derived, recipient);
        for word in 0..5 {
            let mut invalid = secret;
            invalid[word * 8..(word + 1) * 8].copy_from_slice(&BFieldElement::P.to_le_bytes());
            let mut unchanged = [0x33; RECEIVER_BYTES];
            assert_eq!(
                unsafe {
                    olc_pqsh_receiver_public(
                        invalid.as_ptr(),
                        invalid.len(),
                        unchanged.as_mut_ptr(),
                        unchanged.len(),
                    )
                },
                0
            );
            assert_eq!(unchanged, [0x33; RECEIVER_BYTES]);
        }
    }

    #[test]
    fn receiver_abi_rejects_null_and_wrong_widths_without_writing() {
        let mut secret = [0x71; RECEIVER_SECRET_BYTES];
        let mut recipient = [0x29; RECEIVER_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_generate(
                    secret.as_mut_ptr(),
                    secret.len() - 1,
                    recipient.as_mut_ptr(),
                    recipient.len(),
                )
            },
            0
        );
        assert_eq!(secret, [0x71; RECEIVER_SECRET_BYTES]);
        assert_eq!(recipient, [0x29; RECEIVER_BYTES]);
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_generate(
                    std::ptr::null_mut(),
                    secret.len(),
                    recipient.as_mut_ptr(),
                    recipient.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_generate(
                    secret.as_mut_ptr(),
                    secret.len(),
                    recipient.as_mut_ptr(),
                    recipient.len() - 1,
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_public(
                    secret.as_ptr(),
                    secret.len() - 1,
                    recipient.as_mut_ptr(),
                    recipient.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_public(
                    secret.as_ptr(),
                    secret.len(),
                    recipient.as_mut_ptr(),
                    recipient.len() - 1,
                )
            },
            0
        );
        assert_eq!(recipient, [0x29; RECEIVER_BYTES]);
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_public(
                    std::ptr::null(),
                    secret.len(),
                    recipient.as_mut_ptr(),
                    recipient.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_public(
                    secret.as_ptr(),
                    secret.len(),
                    std::ptr::null_mut(),
                    recipient.len(),
                )
            },
            0
        );
        assert_eq!(recipient, [0x29; RECEIVER_BYTES]);
    }

    #[test]
    fn restored_receiver_recovers_only_the_matching_framed_output() {
        let mut secret = [0; RECEIVER_SECRET_BYTES];
        let mut recipient_bytes = [0; RECEIVER_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_generate(
                    secret.as_mut_ptr(),
                    secret.len(),
                    recipient_bytes.as_mut_ptr(),
                    recipient_bytes.len(),
                )
            },
            1
        );
        let receiver = Receiver::from_secret_bytes(&secret).unwrap();
        assert_eq!(receiver.recipient_bytes(), recipient_bytes);
        let recipient = receiver.recipient();

        let note = Note {
            value: 100,
            randomness: triton_vm::prelude::Digest::new([BFieldElement::new(42); 5]),
            owner_lock: recipient.owner_lock,
        };
        let mut payment = public_lifecycle_fixtures().into_iter().next().unwrap().0;
        let base_effects = b"receiver-restore-context";
        payment.effects = base_effects.to_vec();
        payment.commitments = vec![note.commitment()];
        let context = payment.recovery_context();
        let envelope = seal(&note, &recipient, &context, 0).unwrap();
        payment.effects = (base_effects.len() as u32).to_le_bytes().to_vec();
        payment.effects.extend(base_effects);
        payment.effects.extend(1_u32.to_le_bytes());
        payment.effects.extend(envelope);
        let statement = encode_statement(&payment).unwrap();

        let mut recovered = [0x9c; NOTE_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_recover_output(
                    secret.as_ptr(),
                    secret.len(),
                    statement.as_ptr(),
                    statement.len(),
                    0,
                    recovered.as_mut_ptr(),
                    recovered.len(),
                )
            },
            1
        );
        assert_eq!(recovered, *encode_recovered_note(&note));

        let mut wrong_secret = [0; RECEIVER_SECRET_BYTES];
        let mut wrong_recipient = [0; RECEIVER_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_receiver_generate(
                    wrong_secret.as_mut_ptr(),
                    wrong_secret.len(),
                    wrong_recipient.as_mut_ptr(),
                    wrong_recipient.len(),
                )
            },
            1
        );
        let rejects = |key: &[u8], bytes: &[u8], index: u32| {
            let mut output = [0x6d; NOTE_BYTES];
            assert_eq!(
                unsafe {
                    olc_pqsh_recover_output(
                        key.as_ptr(),
                        key.len(),
                        bytes.as_ptr(),
                        bytes.len(),
                        index,
                        output.as_mut_ptr(),
                        output.len(),
                    )
                },
                0
            );
            assert_eq!(output, [0x6d; NOTE_BYTES]);
        };
        rejects(&wrong_secret, &statement, 0);
        rejects(&secret, &statement, 1);
        rejects(&secret, &statement[..statement.len() - 1], 0);
        let mut trailing = statement.clone();
        trailing.push(0);
        rejects(&secret, &trailing, 0);
        let mut changed_context = payment.clone();
        changed_context.effects[4] ^= 1;
        rejects(&secret, &encode_statement(&changed_context).unwrap(), 0);
        let mut malformed_framing = payment.clone();
        malformed_framing.effects[..4].copy_from_slice(&u32::MAX.to_le_bytes());
        rejects(&secret, &encode_statement(&malformed_framing).unwrap(), 0);
    }

    #[test]
    fn recover_output_rejects_bad_buffers_without_writes() {
        let (payment, _, _) = public_payment_fixture();
        let statement = encode_statement(&payment).unwrap();
        let secret = [0_u8; RECEIVER_SECRET_BYTES];
        let mut note = [0x44; NOTE_BYTES];
        assert_eq!(
            unsafe {
                olc_pqsh_recover_output(
                    secret.as_ptr(),
                    secret.len(),
                    statement.as_ptr(),
                    statement.len(),
                    0,
                    note.as_mut_ptr(),
                    note.len() - 1,
                )
            },
            0
        );
        assert_eq!(note, [0x44; NOTE_BYTES]);
        assert_eq!(
            unsafe {
                olc_pqsh_recover_output(
                    secret.as_ptr(),
                    secret.len() - 1,
                    statement.as_ptr(),
                    statement.len(),
                    0,
                    note.as_mut_ptr(),
                    note.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_recover_output(
                    std::ptr::null(),
                    secret.len(),
                    statement.as_ptr(),
                    statement.len(),
                    0,
                    note.as_mut_ptr(),
                    note.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_recover_output(
                    secret.as_ptr(),
                    secret.len(),
                    std::ptr::null(),
                    statement.len(),
                    0,
                    note.as_mut_ptr(),
                    note.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_recover_output(
                    secret.as_ptr(),
                    secret.len(),
                    statement.as_ptr(),
                    statement.len(),
                    0,
                    std::ptr::null_mut(),
                    note.len(),
                )
            },
            0
        );
        assert_eq!(note, [0x44; NOTE_BYTES]);
    }

    #[test]
    fn recover_output_rejects_noncanonical_secret_for_an_otherwise_owned_output() {
        // P normalizes to zero in BFieldElement::new; the receiver codec must
        // reject it before recovery instead of silently normalizing a secret.
        let mut secret = [0; RECEIVER_SECRET_BYTES];
        let receiver = Receiver::from_secret_bytes(&secret).unwrap();
        let recipient = receiver.recipient();
        let note = Note {
            value: 100,
            randomness: Digest::new([BFieldElement::new(42); 5]),
            owner_lock: recipient.owner_lock,
        };
        let mut payment = public_lifecycle_fixtures().into_iter().next().unwrap().0;
        payment.effects = b"noncanonical-secret-regression".to_vec();
        payment.commitments = vec![note.commitment()];
        let envelope = seal(&note, &recipient, &payment.recovery_context(), 0).unwrap();
        let base = payment.effects.clone();
        payment.effects = (base.len() as u32).to_le_bytes().to_vec();
        payment.effects.extend(base);
        payment.effects.extend(1_u32.to_le_bytes());
        payment.effects.extend(envelope);
        let statement = encode_statement(&payment).unwrap();
        let mut recovered = [0x44; NOTE_BYTES];
        let call = |secret: &[u8], recovered: &mut [u8]| unsafe {
            olc_pqsh_recover_output(
                secret.as_ptr(),
                secret.len(),
                statement.as_ptr(),
                statement.len(),
                0,
                recovered.as_mut_ptr(),
                recovered.len(),
            )
        };
        assert_eq!(call(&secret, &mut recovered), 1);
        assert_eq!(recovered, *encode_recovered_note(&note));
        secret[..8].copy_from_slice(&BFieldElement::P.to_le_bytes());
        recovered.fill(0x44);
        assert_eq!(call(&secret, &mut recovered), 0);
        assert_eq!(recovered, [0x44; NOTE_BYTES]);
    }

    #[test]
    fn note_info_reports_only_a_canonical_owned_recovered_note() {
        let receiver = Receiver::generate();
        let recipient = receiver.recipient();
        let note = Note {
            value: 100,
            randomness: Digest::new([BFieldElement::new(42); 5]),
            owner_lock: recipient.owner_lock,
        };
        let secret = receiver.secret_bytes();
        let envelope = seal(&note, &recipient, b"note-info-test", 0).unwrap();
        let recovered = recover(
            &receiver,
            note.commitment(),
            &envelope,
            b"note-info-test",
            0,
        )
        .unwrap();
        let expected_note = encode_recovered_note(&recovered);
        let mut info = [0xa7; 88];

        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret.as_ptr(),
                    secret.len(),
                    expected_note.as_ptr(),
                    expected_note.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            1
        );
        let mut expected_info = [0; 88];
        expected_info[..8].copy_from_slice(&note.value.to_le_bytes());
        for (i, word) in note.commitment().values().iter().enumerate() {
            expected_info[8 + i * 8..16 + i * 8].copy_from_slice(&word.value().to_le_bytes());
        }
        let owner_secret = Digest::new(std::array::from_fn(|i| {
            BFieldElement::new(u64::from_le_bytes(
                secret[i * 8..(i + 1) * 8].try_into().unwrap(),
            ))
        }));
        for (i, word) in note.nullifier(owner_secret).values().iter().enumerate() {
            expected_info[48 + i * 8..56 + i * 8].copy_from_slice(&word.value().to_le_bytes());
        }
        assert_eq!(info, expected_info);

        let max_note = Note {
            value: MAX_MONEY,
            ..note.clone()
        };
        let max_bytes = encode_recovered_note(&max_note);
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret.as_ptr(),
                    secret.len(),
                    max_bytes.as_ptr(),
                    max_bytes.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            1
        );

        let wrong_receiver = Receiver::generate();
        let wrong_secret = wrong_receiver.secret_bytes();
        info.fill(0xa7);
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    wrong_secret.as_ptr(),
                    wrong_secret.len(),
                    expected_note.as_ptr(),
                    expected_note.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            0
        );
        assert_eq!(info, [0xa7; 88]);

        for value in [0, MAX_MONEY + 1, u64::MAX] {
            let mut malformed = *expected_note;
            malformed[..8].copy_from_slice(&value.to_le_bytes());
            info.fill(0xa7);
            assert_eq!(
                unsafe {
                    olc_pqsh_note_info(
                        secret.as_ptr(),
                        secret.len(),
                        malformed.as_ptr(),
                        malformed.len(),
                        info.as_mut_ptr(),
                        info.len(),
                    )
                },
                0
            );
            assert_eq!(info, [0xa7; 88]);
        }

        for offset in [8, 48] {
            let mut malformed = *expected_note;
            malformed[offset..offset + 8].copy_from_slice(&BFieldElement::P.to_le_bytes());
            info.fill(0xa7);
            assert_eq!(
                unsafe {
                    olc_pqsh_note_info(
                        secret.as_ptr(),
                        secret.len(),
                        malformed.as_ptr(),
                        malformed.len(),
                        info.as_mut_ptr(),
                        info.len(),
                    )
                },
                0
            );
            assert_eq!(info, [0xa7; 88]);
        }

        for (secret_len, note_len, info_len) in [
            (secret.len() - 1, expected_note.len(), info.len()),
            (secret.len(), expected_note.len() - 1, info.len()),
            (secret.len(), expected_note.len(), info.len() - 1),
        ] {
            info.fill(0xa7);
            assert_eq!(
                unsafe {
                    olc_pqsh_note_info(
                        secret.as_ptr(),
                        secret_len,
                        expected_note.as_ptr(),
                        note_len,
                        info.as_mut_ptr(),
                        info_len,
                    )
                },
                0
            );
            assert_eq!(info, [0xa7; 88]);
        }

        let secret_plus_one = [0_u8; RECEIVER_SECRET_BYTES + 1];
        let note_plus_one = [0_u8; NOTE_BYTES + 1];
        let mut info_plus_one = [0xa7; NOTE_INFO_BYTES + 1];
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret_plus_one.as_ptr(),
                    secret_plus_one.len(),
                    expected_note.as_ptr(),
                    expected_note.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            0
        );
        assert_eq!(info, [0xa7; 88]);
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret.as_ptr(),
                    secret.len(),
                    note_plus_one.as_ptr(),
                    note_plus_one.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            0
        );
        assert_eq!(info, [0xa7; 88]);
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret.as_ptr(),
                    secret.len(),
                    expected_note.as_ptr(),
                    expected_note.len(),
                    info_plus_one.as_mut_ptr(),
                    info_plus_one.len(),
                )
            },
            0
        );
        assert_eq!(info_plus_one, [0xa7; NOTE_INFO_BYTES + 1]);

        info.fill(0xa7);
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    std::ptr::null(),
                    secret.len(),
                    expected_note.as_ptr(),
                    expected_note.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret.as_ptr(),
                    secret.len(),
                    std::ptr::null(),
                    expected_note.len(),
                    info.as_mut_ptr(),
                    info.len(),
                )
            },
            0
        );
        assert_eq!(
            unsafe {
                olc_pqsh_note_info(
                    secret.as_ptr(),
                    secret.len(),
                    expected_note.as_ptr(),
                    expected_note.len(),
                    std::ptr::null_mut(),
                    info.len(),
                )
            },
            0
        );
        assert_eq!(info, [0xa7; 88]);
    }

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
            crate::payment::payment_parameters(),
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

// The transport has a separate ephemeral seed and never uses a wallet receiver.
// C++ passes fixed-size arrays. Keep panic handling on the Rust side of the ABI.

/// # Safety
/// seed points to 64 readable bytes and public to 1184 disjoint writable bytes.
#[no_mangle]
pub unsafe extern "C" fn olc_transport_public(seed: *const u8, public: *mut u8) -> i32 {
    use ml_kem::{DecapsulationKey768, KeyExport, Seed};
    if seed.is_null() || public.is_null() {
        return 0;
    }
    std::panic::catch_unwind(|| {
        let bytes = unsafe { std::slice::from_raw_parts(seed, 64) };
        let seed = zeroize::Zeroizing::new(Seed::try_from(bytes).unwrap());
        let dk = DecapsulationKey768::from_seed(*seed);
        let encoded = dk.encapsulation_key().to_bytes();
        unsafe { public.copy_from_nonoverlapping(encoded.as_ptr(), encoded.len()) };
        1
    })
    .unwrap_or(0)
}

/// # Safety
/// public points to 1184 readable bytes. ct and secret point to 1088 and 32
/// writable bytes respectively. All three regions must be disjoint.
#[no_mangle]
pub unsafe extern "C" fn olc_transport_encap(public: *const u8, ct: *mut u8, secret: *mut u8) -> i32 {
    use ml_kem::{Encapsulate, EncapsulationKey768};
    if public.is_null() || ct.is_null() || secret.is_null() {
        return 0;
    }
    std::panic::catch_unwind(|| {
        let encoded = unsafe { std::slice::from_raw_parts(public, 1184) };
        let Ok(ek) = EncapsulationKey768::new(&encoded.try_into().unwrap()) else {
            return 0;
        };
        let (ciphertext, shared) = ek.encapsulate();
        let shared = zeroize::Zeroizing::new(shared);
        unsafe {
            ct.copy_from_nonoverlapping(ciphertext.as_ptr(), ciphertext.len());
            secret.copy_from_nonoverlapping(shared.as_ptr(), shared.len());
        }
        1
    })
    .unwrap_or(0)
}

/// # Safety
/// seed and ct point to 64 and 1088 readable bytes respectively.
/// secret points to a disjoint 32-byte writable buffer.
#[no_mangle]
pub unsafe extern "C" fn olc_transport_decap(seed: *const u8, ct: *const u8, secret: *mut u8) -> i32 {
    use ml_kem::{ml_kem_768::Ciphertext, Decapsulate, DecapsulationKey768, Seed};
    if seed.is_null() || ct.is_null() || secret.is_null() {
        return 0;
    }
    std::panic::catch_unwind(|| {
        let bytes = unsafe { std::slice::from_raw_parts(seed, 64) };
        let seed = zeroize::Zeroizing::new(Seed::try_from(bytes).unwrap());
        let dk = DecapsulationKey768::from_seed(*seed);
        let bytes = unsafe { std::slice::from_raw_parts(ct, 1088) };
        let shared = zeroize::Zeroizing::new(dk.decapsulate(&Ciphertext::try_from(bytes).unwrap()));
        unsafe { secret.copy_from_nonoverlapping(shared.as_ptr(), shared.len()) };
        1
    })
    .unwrap_or(0)
}

/// Expand one recipient-scoped viewing key. No spending material is accepted.
///
/// # Safety
/// Both arrays must be readable for the specified lengths. The caller owns
/// the returned opaque handle and must release it with olc_pqsh_view_free.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_view_new(
    seed: *const u8,
    seed_len: usize,
    recipient: *const u8,
    recipient_len: usize,
) -> *mut crate::recovery::IncomingKey {
    if seed.is_null() || recipient.is_null() || seed_len != 64 || recipient_len != RECEIVER_BYTES {
        return std::ptr::null_mut();
    }
    std::panic::catch_unwind(|| {
        let seed = unsafe { std::slice::from_raw_parts(seed, seed_len) };
        let public = unsafe { std::slice::from_raw_parts(recipient, recipient_len) };
        let recipient = crate::recovery::Recipient::from_bytes(public).ok()?;
        let key = crate::recovery::IncomingKey::new(recipient, seed).ok()?;
        Some(Box::into_raw(Box::new(key)))
    })
    .ok()
    .flatten()
    .unwrap_or(std::ptr::null_mut())
}

/// # Safety
/// Pass null or one live, exclusively owned handle returned by olc_pqsh_view_new.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_view_free(key: *mut crate::recovery::IncomingKey) {
    if !key.is_null() {
        drop(unsafe { Box::from_raw(key) });
    }
}

/// Return zero for unowned or invalid outputs.
///
/// # Safety
/// The handle and statement bytes must remain valid throughout the call.
#[no_mangle]
pub unsafe extern "C" fn olc_pqsh_incoming_value(
    key: *const crate::recovery::IncomingKey,
    statement: *const u8,
    statement_len: usize,
    index: u32,
) -> u64 {
    if key.is_null() || statement.is_null()
        || statement_len == 0 || statement_len > MAX_STATEMENT_BYTES || index >= 2
    {
        return 0;
    }
    std::panic::catch_unwind(|| {
        let bytes = unsafe { std::slice::from_raw_parts(statement, statement_len) };
        let payment = decode_statement(bytes).ok()?;
        unsafe { &*key }.value(&payment, index).ok()
    })
    .ok()
    .flatten()
    .unwrap_or(0)
}
