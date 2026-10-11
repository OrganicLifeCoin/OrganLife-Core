use std::fs::{File, OpenOptions};
use std::io;
use std::io::{Read, Write};
use std::path::Path;

use triton_vm::prelude::*;

pub mod builder;
pub mod ffi;
pub mod payment;
pub mod recovery;

pub const MAX_PROOF_FILE_BYTES: usize = 1024 * 1024;

fn sample_program() -> Program {
    triton_program!(
        read_io 1                       // claimed sum
        call sum_of_squares_secret_in   // claimed sum, witness sum
        eq                              // claimed sum == witness sum
        assert halt

        sum_of_squares_secret_in:
            divine 1 dup 0 mul
            divine 1 dup 0 mul add
            divine 1 dup 0 mul add
            return
    )
}

pub fn sample_claim() -> Claim {
    Claim::about_program(&sample_program()).with_input(vec![bfe!(227)])
}

pub fn sample_proof() -> (Stark, Claim, Proof) {
    let program = sample_program();
    let public_input = PublicInput::from([bfe!(227)]);
    let secret_input = [5, 9, 11].map(|value| bfe!(value));
    triton_vm::prove_program(program, public_input, NonDeterminism::from(secret_input)).unwrap()
}

pub fn encode_proof_bytes(proof: &Proof) -> Vec<u8> {
    proof
        .encode()
        .into_iter()
        .flat_map(|word| word.value().to_le_bytes())
        .collect()
}

pub fn decode_proof_bytes(bytes: &[u8]) -> io::Result<Proof> {
    if bytes.len() > MAX_PROOF_FILE_BYTES {
        return Err(invalid_data("proof file exceeds the 1 MiB benchmark cap"));
    }
    if !bytes.len().is_multiple_of(8) {
        return Err(invalid_data("proof byte length is not divisible by 8"));
    }
    let mut words = Vec::with_capacity(bytes.len() / 8);
    for chunk in bytes.as_chunks::<8>().0 {
        let value = u64::from_le_bytes(*chunk);
        if value >= BFieldElement::P {
            return Err(invalid_data("proof contains a noncanonical field element"));
        }
        words.push(BFieldElement::new(value));
    }
    let proof = Proof::decode(&words)
        .map(|proof| *proof)
        .map_err(|error| invalid_data(format!("malformed proof encoding: {error}")))?;
    if proof.encode() != words {
        return Err(invalid_data(
            "proof encoding is not canonical or has trailing words",
        ));
    }
    Ok(proof)
}

pub fn verify_fixture_proof_bytes(bytes: &[u8]) -> io::Result<()> {
    let proof = decode_proof_bytes(bytes)?;
    if triton_vm::verify(Stark::default(), &sample_claim(), &proof) {
        Ok(())
    } else {
        Err(invalid_data(
            "proof does not verify for the fixed sample claim",
        ))
    }
}

pub fn write_proof_file(path: &Path, proof: &Proof) -> io::Result<()> {
    let bytes = encode_proof_bytes(proof);
    if bytes.len() > MAX_PROOF_FILE_BYTES {
        return Err(invalid_data("proof file exceeds the 1 MiB benchmark cap"));
    }
    let mut file = OpenOptions::new().write(true).create_new(true).open(path)?;
    file.write_all(&bytes)
}

pub fn read_proof_file(path: &Path) -> io::Result<Vec<u8>> {
    let mut bytes = Vec::new();
    File::open(path)?
        .take((MAX_PROOF_FILE_BYTES + 1) as u64)
        .read_to_end(&mut bytes)?;
    if bytes.len() > MAX_PROOF_FILE_BYTES {
        return Err(invalid_data("proof file exceeds the 1 MiB benchmark cap"));
    }
    Ok(bytes)
}

fn invalid_data(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

#[cfg(test)]
fn verify_claim(stark: Stark, claim: &Claim, proof: &Proof) -> bool {
    triton_vm::verify(stark, claim, proof)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn accepts_sample_and_rejects_changed_claim_or_proof() {
        let (stark, claim, proof) = sample_proof();
        assert!(verify_claim(stark, &claim, &proof));
        assert!(verify_claim(stark, &claim, &proof));
        let decoded_proof = *Proof::decode(&proof.encode()).unwrap();
        let decoded_claim = *Claim::decode(&claim.encode()).unwrap();
        assert_eq!(proof, decoded_proof);
        assert_eq!(claim, decoded_claim);
        assert!(verify_claim(stark, &decoded_claim, &decoded_proof));

        let mut changed_public_claim = claim.clone();
        changed_public_claim.input[0] += bfe!(1);
        assert!(!verify_claim(stark, &changed_public_claim, &proof));
        let changed_fixture_claim = sample_claim().with_input(vec![bfe!(228)]);
        assert!(!verify_claim(
            Stark::default(),
            &changed_fixture_claim,
            &proof
        ));

        let mut changed_program = claim.clone();
        changed_program.program_digest = triton_program!(halt).hash();
        assert!(!verify_claim(stark, &changed_program, &proof));

        let mut corrupted_proof = proof.clone();
        corrupted_proof.0[0] += bfe!(1);
        assert!(!verify_claim(stark, &claim, &corrupted_proof));

        let mut truncated_proof = proof.clone();
        truncated_proof.0.pop();
        assert!(!verify_claim(stark, &claim, &truncated_proof));

        let sample_bytes = encode_proof_bytes(&proof);
        assert!(verify_fixture_proof_bytes(&sample_bytes).is_ok());
        assert_eq!(decode_proof_bytes(&sample_bytes).unwrap(), proof);

        let file_path = std::env::temp_dir().join(format!(
            "pq-shielded-stark-{}-{}.proof",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        write_proof_file(&file_path, &proof).unwrap();
        let imported = read_proof_file(&file_path).unwrap();
        assert!(verify_fixture_proof_bytes(&imported).is_ok());
        assert_eq!(
            write_proof_file(&file_path, &proof).unwrap_err().kind(),
            std::io::ErrorKind::AlreadyExists
        );
        std::fs::remove_file(&file_path).unwrap();
        std::fs::write(&file_path, vec![0; MAX_PROOF_FILE_BYTES + 1]).unwrap();
        assert!(read_proof_file(&file_path).is_err());
        std::fs::remove_file(&file_path).unwrap();

        let other_program = triton_program!(read_io 1 pop 1 halt);
        let (_, other_claim, other_proof) = triton_vm::prove_program(
            other_program,
            PublicInput::from([bfe!(227)]),
            NonDeterminism::default(),
        )
        .unwrap();
        assert_eq!(sample_claim().input, other_claim.input);
        assert_eq!(sample_claim().output, other_claim.output);
        let other_bytes = encode_proof_bytes(&other_proof);
        assert!(verify_fixture_proof_bytes(&other_bytes).is_err());

        assert!(decode_proof_bytes(&[]).is_err());
        let huge_length = BFieldElement::new(0xffff_ffff).value().to_le_bytes();
        assert!(decode_proof_bytes(&huge_length).is_err());
        assert!(decode_proof_bytes(&(BFieldElement::P - 1).to_le_bytes()).is_err());
        let mut noncanonical = sample_bytes.clone();
        let last_word = noncanonical.len() - 8;
        noncanonical[last_word..].copy_from_slice(&BFieldElement::P.to_le_bytes());
        assert!(decode_proof_bytes(&noncanonical).is_err());

        let mut trailing = sample_bytes.clone();
        trailing.extend_from_slice(&[0; 8]);
        assert!(decode_proof_bytes(&trailing).is_err());

        let truncated = &sample_bytes[..sample_bytes.len() - 8];
        assert!(decode_proof_bytes(truncated).is_err());
        assert!(decode_proof_bytes(&sample_bytes[..sample_bytes.len() - 1]).is_err());
        assert!(decode_proof_bytes(&vec![0; MAX_PROOF_FILE_BYTES + 1]).is_err());
    }
}
