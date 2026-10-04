use std::time::Instant;

use pq_shielded_stark_benchmark::sample_proof;
use triton_vm::prelude::BFieldCodec;

fn main() {
    let proving_start = Instant::now();
    let (stark, claim, proof) = sample_proof();
    let proving_ms = proving_start.elapsed().as_secs_f64() * 1_000.0;

    let verification_start = Instant::now();
    let verified = triton_vm::verify(stark, &claim, &proof);
    let verification_ms = verification_start.elapsed().as_secs_f64() * 1_000.0;
    assert!(verified, "the generated proof must verify");

    let proof_bytes = proof.encode().len() * 8;
    let claim_bytes = claim.encode().len() * 8;
    println!("backend: triton-vm 9.0.0");
    println!("conjectured_security_bits: {}", stark.security_level);
    println!("fri_expansion_factor: {}", stark.fri_expansion_factor);
    println!("sample_setup_and_proving_ms: {proving_ms:.3}");
    println!("verification_ms: {verification_ms:.3}");
    println!("native_canonical_proof_bytes: {proof_bytes}");
    println!("native_claim_bytes: {claim_bytes}");
}
