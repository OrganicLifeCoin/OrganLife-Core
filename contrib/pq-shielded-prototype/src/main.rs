use std::time::Instant;
use std::{env, io, process};

use pq_shielded_stark_benchmark::{
    read_proof_file, sample_proof, verify_fixture_proof_bytes, write_proof_file,
};
use triton_vm::prelude::BFieldCodec;

fn main() {
    if let Err(error) = run() {
        eprintln!("{error}");
        process::exit(2);
    }
}

fn run() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = env::args_os();
    let _program = args.next();
    let command = args.next();
    let path = args.next();
    if let Some(command) = command {
        let path = path.ok_or_else(usage_error)?;
        if args.next().is_some() {
            return Err(usage_error().into());
        }
        match command.to_str() {
            Some("prove") => {
                let (_, _, proof) = sample_proof();
                write_proof_file(path.as_ref(), &proof)?;
                println!(
                    "proof written ({} canonical bytes)",
                    proof.encode().len() * 8
                );
                return Ok(());
            }
            Some("verify") => {
                let bytes = read_proof_file(path.as_ref())?;
                verify_fixture_proof_bytes(&bytes)?;
                println!("proof verified for the fixed sample claim");
                return Ok(());
            }
            _ => return Err(usage_error().into()),
        }
    }
    if path.is_some() {
        return Err(usage_error().into());
    }

    benchmark();
    Ok(())
}

fn usage_error() -> io::Error {
    io::Error::new(
        io::ErrorKind::InvalidInput,
        "usage: pq-shielded-stark-benchmark [prove <new-file> | verify <file>]",
    )
}

fn benchmark() {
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
