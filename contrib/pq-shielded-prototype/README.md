# Native STARK feasibility benchmark

This standalone experiment uses Triton VM 9.0.0 to prove knowledge of three
field elements whose squares sum to the public claim 227. The witness is used
only during proof generation. This is a native STARK test, not a complete
private-payment protocol, and it is not quantum certification.

Run with Rust 1.89 or newer:

```sh
cargo +1.89.0 run --locked --release
cargo +1.89.0 test --locked --release
cargo +1.89.0 run --locked --release -- prove sample.proof
cargo +1.89.0 run --locked --release -- verify sample.proof
```

`prove` refuses to overwrite an existing file. `verify` reads only the proof
words and constructs the fixed program digest and public claim locally; files
cannot choose their own claim or STARK parameters. The native proof encoding is
little-endian 64-bit field words. Imports are capped at 1 MiB for this
experiment, must have canonical field values and an exact BFieldCodec encoding,
and must verify against the fixed sample. The bundled witness is public test
data, so this cross-machine transfer fixture demonstrates no payment privacy.

The benchmark reports wall-clock sample setup plus proving time, and a separate
verification time. Setup includes construction of the program and inputs. The
reported proof and claim sizes are Triton BFieldCodec word counts represented
as eight-byte little-endian field elements; they are not a transaction format.
The sample predicate is deliberately tiny and does not measure a shielded
payment circuit, network costs, wallet integration, or production throughput.
The output includes the STARK security parameter, which Triton labels
conjectured, and the FRI expansion factor. The experiment does not independently
assess the security claim.

The sample currently produces roughly 570 kB of native encoded proof data.
This already exceeds both OLC's ordinary PQ transaction limit (10,000 bytes)
and its general post-Sapling transaction limit (400,000 bytes). Those limits
are unchanged. A payment protocol needs its own reviewed security parameters,
privacy relation and resource budget before any node integration; this benchmark
does not authorize increasing those limits or replacing native proofs with an
elliptic-curve wrapper.
