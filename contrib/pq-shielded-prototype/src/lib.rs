use triton_vm::prelude::*;

pub fn sample_proof() -> (Stark, Claim, Proof) {
    let program = triton_program!(
        read_io 1                       // claimed sum
        call sum_of_squares_secret_in   // claimed sum, witness sum
        eq                              // claimed sum == witness sum
        assert halt

        sum_of_squares_secret_in:
            divine 1 dup 0 mul
            divine 1 dup 0 mul add
            divine 1 dup 0 mul add
            return
    );
    let public_input = PublicInput::from([bfe!(227)]);
    let secret_input = [5, 9, 11].map(|value| bfe!(value));
    triton_vm::prove_program(program, public_input, NonDeterminism::from(secret_input)).unwrap()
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

        let mut changed_program = claim.clone();
        changed_program.program_digest = triton_program!(halt).hash();
        assert!(!verify_claim(stark, &changed_program, &proof));

        let mut corrupted_proof = proof.clone();
        corrupted_proof.0[0] += bfe!(1);
        assert!(!verify_claim(stark, &claim, &corrupted_proof));

        let mut truncated_proof = proof;
        truncated_proof.0.pop();
        assert!(!verify_claim(stark, &claim, &truncated_proof));
    }
}
