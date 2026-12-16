use std::io::{Read, Write};
use std::time::Instant;
use std::{env, io, process};

use pq_shielded_stark_benchmark::{
    decode_proof_bytes,
    ffi::{encode_statement, prove_bound_fixture, MAX_STATEMENT_BYTES},
    payment::{payment_demo, prove_payment, public_payment_fixture},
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
        if command == "payment-demo" {
            if path.is_some() || args.next().is_some() {
                return Err(usage_error().into());
            }
            println!("disposable fake funds; not a privacy certificate");
            println!("final_fake_pool_balance: {}", payment_demo()?);
            return Ok(());
        }
        if command == "export-lifecycle-statement" {
            let action = path
                .as_deref()
                .and_then(|value| value.to_str())
                .ok_or_else(usage_error)?;
            let output = args.next().ok_or_else(usage_error)?;
            if args.next().is_some() {
                return Err(usage_error().into());
            }
            let index = match action {
                "deposit" => 0,
                "transfer" => 1,
                "withdraw" => 2,
                _ => return Err(usage_error().into()),
            };
            let statement = encode_statement(
                &pq_shielded_stark_benchmark::payment::public_lifecycle_fixtures()[index].0,
            )?;
            let mut file = std::fs::OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(output)?;
            file.write_all(&statement)?;
            println!(
                "public lifecycle statement written ({} bytes)",
                statement.len()
            );
            return Ok(());
        }
        let path = path.ok_or_else(usage_error)?;
        if command == "prove-bound-fixture" {
            let output = args.next().ok_or_else(usage_error)?;
            if args.next().is_some() {
                return Err(usage_error().into());
            }
            let mut statement = Vec::new();
            std::fs::File::open(path)?
                .take(MAX_STATEMENT_BYTES as u64 + 1)
                .read_to_end(&mut statement)?;
            let proof = prove_bound_fixture(&statement)?;
            write_proof_file(output.as_ref(), &proof)?;
            println!(
                "public bound fixture proof written ({} canonical bytes)",
                proof.encode().len() * 8
            );
            return Ok(());
        }
        if args.next().is_some() {
            return Err(usage_error().into());
        }
        match command.to_str() {
            Some("export-payment-statement") => {
                let statement = encode_statement(&public_payment_fixture().0)?;
                let mut file = std::fs::OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .open(path)?;
                file.write_all(&statement)?;
                println!(
                    "public experimental statement written ({} bytes)",
                    statement.len()
                );
                return Ok(());
            }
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
            Some("prove-payment") => {
                let (payment, spends, outputs) = public_payment_fixture();
                let start = Instant::now();
                let proof = prove_payment(&payment, &spends, &outputs)?;
                println!(
                    "payment_setup_and_proving_ms: {:.3}",
                    start.elapsed().as_secs_f64() * 1000.0
                );
                write_proof_file(path.as_ref(), &proof)?;
                println!(
                    "public fixture payment proof written ({} canonical bytes)",
                    proof.encode().len() * 8
                );
                return Ok(());
            }
            Some("verify-payment") => {
                let payment = public_payment_fixture().0;
                let proof = decode_proof_bytes(&read_proof_file(path.as_ref())?)?;
                let claim = payment.claim()?;
                let start = Instant::now();
                if !triton_vm::verify(pq_shielded_stark_benchmark::payment::payment_parameters(), &claim, &proof) {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "invalid fixed payment proof",
                    )
                    .into());
                }
                println!(
                    "payment_verification_ms: {:.3}",
                    start.elapsed().as_secs_f64() * 1000.0
                );
                println!("proof verified for the fixed public payment fixture");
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
        "usage: pq-shielded-stark-benchmark [payment-demo | prove <new-file> | verify <file> | prove-payment <new-file> | verify-payment <file> | export-payment-statement <new-file> | export-lifecycle-statement <deposit|transfer|withdraw> <new-file> | prove-bound-fixture <statement-file> <new-proof-file>]",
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
