//! Disposable payment-relation experiment. Not a consensus or privacy protocol.
use std::collections::{BTreeMap, BTreeSet};
use std::sync::{Mutex, OnceLock};
use triton_vm::prelude::*;
use zeroize::{Zeroize, Zeroizing};

// BFieldElement is a single u64 in the pinned twenty-first crate. Wipe
// each initialized word, never the Vec header or an arbitrary Rust type.
fn wipe_fields(fields: &mut [BFieldElement]) {
    for field in fields {
        // SAFETY: BFieldElement has no references and zero represents zero.
        unsafe { zeroize::zeroize_flat_type(field) }
    }
}

struct PrivateWords(Vec<BFieldElement>);

impl Zeroize for PrivateWords {
    fn zeroize(&mut self) {
        wipe_fields(&mut self.0);
    }
}

const CONTEXT: &[u8] = b"OLC-PQSH-standalone-v0";
pub const EXPERIMENT_ID: [u8; 32] = *b"OLC-PQSH-offline-experiment-0000";
pub const MAX_MONEY: u64 = 77_777_777_700_000_000;
pub const TREE_DEPTH: usize = 32;

fn prefix(role: u32, length: usize) -> Vec<BFieldElement> {
    let mut words = vec![bfe!(CONTEXT.len() as u32)];
    words.extend(CONTEXT.iter().map(|&byte| bfe!(byte)));
    words.extend(
        EXPERIMENT_ID
            .as_chunks::<4>()
            .0
            .iter()
            .map(|chunk| bfe!(u32::from_le_bytes(*chunk))),
    );
    words.extend([bfe!(0), bfe!(role), bfe!(length as u32)]);
    words
}

fn hash(role: u32, words: &[BFieldElement]) -> Digest {
    let input = prefix(role, words.len());
    let mut input = Zeroizing::new(PrivateWords(input));
    input.0.extend_from_slice(words);
    Tip5::hash_varlen(&input.0)
}

fn load(address: usize) -> String {
    format!("push {address} read_mem 1 pop 1 ")
}

fn store(address: usize) -> String {
    format!("push {address} write_mem 1 pop 1 ")
}

// Uses the VM's native Tip5 instructions, with the library's variable-length padding.
fn hash_code(role: u32, sources: &[String], destination: usize) -> String {
    let mut words: Vec<String> = prefix(role, sources.len())
        .iter()
        .map(|word| format!("push {} ", word.value()))
        .collect();
    words.extend_from_slice(sources);
    words.push("push 1 ".into());
    while !words.len().is_multiple_of(10) {
        words.push("push 0 ".into());
    }
    let mut code = String::from("sponge_init ");
    for chunk in words.chunks(10) {
        for source in chunk.iter().rev() {
            code.push_str(source);
        }
        code.push_str("sponge_absorb ");
    }
    code.push_str(&format!(
        "sponge_squeeze push {destination} write_mem 5 pop 1 pop 5 "
    ));
    code
}

pub fn ownership_program() -> Program {
    let mut code = String::new();
    for address in 100..105 {
        code.push_str("divine 1 ");
        code.push_str(&store(address));
    }
    code.push_str(&hash_code(
        1,
        &(100..105).map(load).collect::<Vec<_>>(),
        200,
    ));
    for address in 200..205 {
        code.push_str(&load(address));
        code.push_str("read_io 1 eq assert ");
    }
    code.push_str("halt");
    Program::from_code(&code).expect("locally generated ownership program")
}

#[derive(Clone)]
pub struct Note {
    pub value: u64,
    pub randomness: Digest,
    pub owner_lock: Digest,
}

fn limbs(value: u64) -> [BFieldElement; 2] {
    [bfe!(value as u32), bfe!((value >> 32) as u32)]
}

impl Drop for Note {
    fn drop(&mut self) {
        self.value.zeroize();
        wipe_fields(&mut self.randomness.0);
        wipe_fields(&mut self.owner_lock.0);
    }
}

impl Note {
    fn append_words(&self, words: &mut Vec<BFieldElement>) {
        words.extend(limbs(self.value));
        words.extend(self.randomness.values());
        words.extend(self.owner_lock.values());
    }

    #[cfg(test)]
    fn words(&self) -> Vec<BFieldElement> {
        let mut words = Vec::with_capacity(12);
        self.append_words(&mut words);
        words
    }

    pub fn commitment(&self) -> Digest {
        let mut words = Zeroizing::new(PrivateWords(Vec::with_capacity(12)));
        self.append_words(&mut words.0);
        hash(2, &words.0)
    }

    pub fn nullifier(&self, secret: Digest) -> Digest {
        let mut words = Zeroizing::new(PrivateWords(Vec::with_capacity(10)));
        words.0.extend(secret.values());
        words.0.extend(self.commitment().values());
        hash(3, &words.0)
    }
}

pub fn owner_lock(secret: Digest) -> Digest {
    hash(1, &secret.values())
}

pub fn empty_leaf() -> Digest {
    hash(4, &[])
}

pub fn commitment_leaf(commitment: Digest) -> Digest {
    hash(5, &commitment.values())
}

pub fn node(left: Digest, right: Digest) -> Digest {
    hash(6, &[left.values(), right.values()].concat())
}

#[derive(Clone, PartialEq, Eq)]
pub struct NoteTree {
    commitments: BTreeSet<Digest>,
    nodes: BTreeMap<(usize, u32), Digest>,
    empty: [Digest; TREE_DEPTH + 1],
}

impl Default for NoteTree {
    fn default() -> Self {
        let mut empty = [Digest::default(); TREE_DEPTH + 1];
        empty[0] = empty_leaf();
        for level in 0..TREE_DEPTH {
            empty[level + 1] = node(empty[level], empty[level]);
        }
        Self {
            commitments: BTreeSet::new(),
            nodes: BTreeMap::new(),
            empty,
        }
    }
}

impl NoteTree {
    pub fn root(&self) -> Digest {
        self.at(TREE_DEPTH, 0)
    }
    pub fn count(&self) -> u32 {
        self.commitments.len() as u32
    }

    fn at(&self, level: usize, index: u32) -> Digest {
        self.nodes
            .get(&(level, index))
            .copied()
            .unwrap_or(self.empty[level])
    }

    pub fn append(&mut self, commitment: Digest) -> Result<u32, &'static str> {
        if self.count() == u32::MAX || self.commitments.contains(&commitment) {
            return Err("full tree or duplicate commitment");
        }
        let index = self.count();
        self.commitments.insert(commitment);
        self.nodes.insert((0, index), commitment_leaf(commitment));
        let mut position = index;
        for level in 0..TREE_DEPTH {
            let left = position & !1;
            let parent = node(self.at(level, left), self.at(level, left + 1));
            position /= 2;
            self.nodes.insert((level + 1, position), parent);
        }
        Ok(index)
    }

    pub fn path(&self, index: u32) -> Result<[Digest; TREE_DEPTH], &'static str> {
        if index >= self.count() {
            return Err("unoccupied leaf");
        }
        Ok(std::array::from_fn(|level| {
            self.at(level, (index >> level) ^ 1)
        }))
    }
}

pub struct Spend {
    pub note: Note,
    pub secret: Digest,
    pub index: u32,
    pub path: [Digest; TREE_DEPTH],
}

impl Drop for Spend {
    fn drop(&mut self) {
        wipe_fields(&mut self.secret.0);
        self.index.zeroize();
        for sibling in &mut self.path {
            wipe_fields(&mut sibling.0);
        }
        // The note's own Drop runs after this method.
    }
}

impl Spend {
    fn append_words(&self, words: &mut Vec<BFieldElement>) {
        self.note.append_words(words);
        words.extend(self.secret.values());
        words.push(bfe!(self.index));
        for sibling in &self.path {
            words.extend(sibling.values());
        }
    }

    #[cfg(test)]
    fn words(&self) -> Vec<BFieldElement> {
        let mut words = Vec::with_capacity(178);
        self.append_words(&mut words);
        words
    }
}

fn equals_digest(left: usize, right: usize) -> String {
    (0..5)
        .map(|i| format!("{}{}eq assert ", load(left + i), load(right + i)))
        .collect()
}

fn maximum_check(address: usize) -> String {
    // Every caller sums a bounded number of bounded operands, so no field wrap is possible.
    format!(
        "push {MAX_MONEY} {}push -1 mul add split pop 1 push {} swap 1 lt assert ",
        load(address),
        (MAX_MONEY >> 32) + 1
    )
}

fn amount_code(low: usize, destination: usize, positive: bool) -> String {
    let mut code = format!("{}split pop 1 push 0 eq assert ", load(low));
    code.push_str(&format!(
        "push {} {}lt assert ",
        (MAX_MONEY >> 32) + 1,
        load(low + 1)
    ));
    code.push_str(&format!(
        "{}push 4294967296 mul {}add {}",
        load(low + 1),
        load(low),
        store(destination)
    ));
    code.push_str(&maximum_check(destination));
    if positive {
        code.push_str(&format!("{}push 0 eq push 0 eq assert ", load(destination)));
    }
    code
}

fn note_code(base: usize, root: usize, count: usize, nullifier: usize) -> String {
    let mut code = amount_code(base, 2060, true);
    code.push_str(&hash_code(
        1,
        &(base + 12..base + 17).map(load).collect::<Vec<_>>(),
        2000,
    ));
    code.push_str(&equals_digest(2000, base + 7));
    code.push_str(&hash_code(
        2,
        &(base..base + 12).map(load).collect::<Vec<_>>(),
        2010,
    ));
    let sources: Vec<_> = (base + 12..base + 17).chain(2010..2015).map(load).collect();
    code.push_str(&hash_code(3, &sources, 2020));
    code.push_str(&equals_digest(2020, nullifier));
    code.push_str(&hash_code(
        5,
        &(2010..2015).map(load).collect::<Vec<_>>(),
        2030,
    ));
    code.push_str(&format!(
        "{}{}lt assert {}{}",
        load(count),
        load(base + 17),
        load(base + 17),
        store(2040)
    ));
    for level in 0..TREE_DEPTH {
        for i in 0..5 {
            code.push_str(&load(base + 18 + level * 5 + i));
            code.push_str(&store(2050 + i));
        }
        code.push_str(&format!(
            "push 2 {}div_mod {}{}",
            load(2040),
            store(2041),
            store(2040)
        ));
        code.push_str(&format!(
            "{}skiz call node_right {}push 0 eq skiz call node_left ",
            load(2041),
            load(2041)
        ));
    }
    code.push_str(&format!("{}push 0 eq assert ", load(2040)));
    code.push_str(&equals_digest(2030, root));
    code
}

fn node_subroutines() -> String {
    let left: Vec<_> = (2030..2035).chain(2050..2055).map(load).collect();
    let right: Vec<_> = (2050..2055).chain(2030..2035).map(load).collect();
    format!(
        "node_left: {} return node_right: {} return ",
        hash_code(6, &left, 2030),
        hash_code(6, &right, 2030)
    )
}

pub fn note_program() -> Program {
    let mut code = String::new();
    for address in 0..11 {
        code.push_str("read_io 1 ");
        code.push_str(&store(address));
    }
    for address in 1000..1178 {
        code.push_str("divine 1 ");
        code.push_str(&store(address));
    }
    code.push_str(&note_code(1000, 0, 5, 6));
    code.push_str("halt ");
    code.push_str(&node_subroutines());
    Program::from_code(&code).expect("locally generated note program")
}

pub fn note_claim(tree: &NoteTree, spend: &Spend) -> Claim {
    let mut words = tree.root().values().to_vec();
    words.push(bfe!(tree.count()));
    words.extend(spend.note.nullifier(spend.secret).values());
    Claim::about_program(&note_program()).with_input(words)
}

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum Action {
    Deposit = 0,
    Transfer = 1,
    Withdraw = 2,
}

#[derive(Clone)]
pub struct Payment {
    pub action: Action,
    pub root: Digest,
    pub occupied: u32,
    pub nullifiers: Vec<Digest>,
    pub commitments: Vec<Digest>,
    pub deposit: u64,
    pub withdrawal: u64,
    pub fee: u64,
    pub effects: Vec<u8>,
}

impl Payment {
    pub(crate) fn check_shape(&self) -> Result<(), &'static str> {
        let inputs = self.nullifiers.len();
        let outputs = self.commitments.len();
        let shape = match self.action {
            Action::Deposit => inputs == 0 && (1..=2).contains(&outputs),
            Action::Transfer => (1..=2).contains(&inputs) && (1..=2).contains(&outputs),
            Action::Withdraw => (1..=2).contains(&inputs) && outputs <= 2,
        };
        if !shape || self.effects.len() > 4096 {
            return Err("invalid payment shape or effects size");
        }
        Ok(())
    }

    fn words(&self) -> Vec<BFieldElement> {
        let mut words: Vec<_> = EXPERIMENT_ID
            .as_chunks::<4>()
            .0
            .iter()
            .map(|chunk| bfe!(u32::from_le_bytes(*chunk)))
            .collect();
        words.extend([
            bfe!(0),
            bfe!(self.action as u32),
            bfe!(self.nullifiers.len() as u32),
            bfe!(self.commitments.len() as u32),
        ]);
        words.extend(self.root.values());
        words.push(bfe!(self.occupied));
        words.extend(limbs(self.deposit));
        words.extend(limbs(self.withdrawal));
        words.extend(limbs(self.fee));
        let mut effects = vec![bfe!(self.effects.len() as u32)];
        effects.extend(self.effects.chunks(4).map(|chunk| {
            let mut bytes = [0; 4];
            bytes[..chunk.len()].copy_from_slice(chunk);
            bfe!(u32::from_le_bytes(bytes))
        }));
        words.extend(hash(7, &effects).values());
        for digest in self.nullifiers.iter().chain(&self.commitments) {
            words.extend(digest.values());
        }
        words
    }

    pub fn claim(&self) -> Result<Claim, &'static str> {
        let (_, base_claim) = cached_payment_program(self)?;
        Ok(base_claim.with_input(self.words()))
    }

    /// Call before adding envelopes: fixed statement plus length-prefixed base effects.
    pub fn recovery_context(&self) -> Vec<u8> {
        let words = self.words();
        let mut bytes: Vec<_> = words[..24]
            .iter()
            .chain(&words[29..])
            .flat_map(|word| word.value().to_le_bytes())
            .collect();
        bytes.extend((self.effects.len() as u32).to_le_bytes());
        bytes.extend(&self.effects);
        bytes
    }
}

fn cached_payment_program(payment: &Payment) -> Result<(Program, Claim), &'static str> {
    payment.check_shape()?;
    let key = (
        payment.action as u8,
        payment.nullifiers.len(),
        payment.commitments.len(),
    );
    static CACHE: OnceLock<Mutex<BTreeMap<(u8, usize, usize), (Program, Claim)>>> = OnceLock::new();
    let cache = CACHE.get_or_init(|| Mutex::new(BTreeMap::new()));
    if let Ok(guard) = cache.lock() {
        if let Some(entry) = guard.get(&key) {
            return Ok(entry.clone());
        }
    }
    let program = build_payment_program(payment)?;
    let claim = Claim::about_program(&program);
    if let Ok(mut guard) = cache.lock() {
        guard.insert(key, (program.clone(), claim.clone()));
    }
    Ok((program, claim))
}

pub fn payment_program(payment: &Payment) -> Result<Program, &'static str> {
    Ok(cached_payment_program(payment)?.0)
}

fn build_payment_program(payment: &Payment) -> Result<Program, &'static str> {
    payment.check_shape()?;
    let inputs = payment.nullifiers.len();
    let outputs = payment.commitments.len();
    let mut code = String::new();
    for address in 0..29 + 5 * (inputs + outputs) {
        code.push_str("read_io 1 ");
        code.push_str(&store(address));
    }
    for (address, value) in payment.words()[..12].iter().enumerate() {
        code.push_str(&format!(
            "{}push {} eq assert ",
            load(address),
            value.value()
        ));
    }
    code.push_str(&format!("{}split pop 1 push 0 eq assert ", load(17)));
    for (low, destination, positive) in [
        (18, 900, payment.action == Action::Deposit),
        (20, 901, payment.action == Action::Withdraw),
        (22, 902, false),
    ] {
        code.push_str(&amount_code(low, destination, positive));
    }
    if payment.action != Action::Deposit {
        code.push_str(&format!("{}push 0 eq assert ", load(900)));
    }
    if payment.action != Action::Withdraw {
        code.push_str(&format!("{}push 0 eq assert ", load(901)));
    }
    code.push_str(&format!("push 0 {}push 0 {}", store(910), store(911)));
    for input in 0..inputs {
        let base = 1000 + input * 200;
        for address in base..base + 178 {
            code.push_str("divine 1 ");
            code.push_str(&store(address));
        }
        code.push_str(&note_code(base, 12, 17, 29 + input * 5));
        code.push_str(&format!("{}{}add {}", load(910), load(2060), store(910)));
    }
    for output in 0..outputs {
        let base = 3000 + output * 20;
        for address in base..base + 12 {
            code.push_str("divine 1 ");
            code.push_str(&store(address));
        }
        code.push_str(&amount_code(base, 2060, true));
        code.push_str(&hash_code(
            2,
            &(base..base + 12).map(load).collect::<Vec<_>>(),
            2010,
        ));
        code.push_str(&equals_digest(2010, 29 + (inputs + output) * 5));
        code.push_str(&format!("{}{}add {}", load(911), load(2060), store(911)));
    }
    for (count, start) in [(inputs, 29), (outputs, 29 + inputs * 5)] {
        if count == 2 {
            code.push_str("push 1 ");
            for i in 0..5 {
                code.push_str(&format!(
                    "{}{}eq mul ",
                    load(start + i),
                    load(start + 5 + i)
                ));
            }
            code.push_str("push 0 eq assert ");
        }
    }
    code.push_str(&format!("{}{}add {}", load(910), load(900), store(912)));
    code.push_str(&format!(
        "{}{}add {}add {}",
        load(911),
        load(901),
        load(902),
        store(913)
    ));
    code.push_str(&maximum_check(912));
    code.push_str(&maximum_check(913));
    code.push_str(&format!("{}{}eq assert halt ", load(912), load(913)));
    code.push_str(&node_subroutines());
    Ok(Program::from_code(&code).expect("locally generated bounded payment program"))
}

/// Regtest payment profile. Select 86 FRI queries at expansion 8 (Triton
/// rounds down when dividing the parameter by log2(expansion)). This is
/// a conjectured setting, not a bound on end-to-end quantum soundness.
pub fn payment_parameters() -> Stark {
    const LOG_EXPANSION: usize = 3;
    const QUERIES: usize = 86;
    const TARGET: usize = 128;
    const _: () = assert!(QUERIES * LOG_EXPANSION >= 2 * TARGET);
    const _: () = assert!(triton_vm::fri::GRINDING_BITS >= 16);
    Stark::new(QUERIES * LOG_EXPANSION, LOG_EXPANSION)
}

pub fn prove_payment(
    payment: &Payment,
    spends: &[Spend],
    outputs: &[Note],
) -> Result<Proof, &'static str> {
    prove_with_parameters(payment_parameters(), payment, spends, outputs)
}

fn prove_with_parameters(
    parameters: Stark,
    payment: &Payment,
    spends: &[Spend],
    outputs: &[Note],
) -> Result<Proof, &'static str> {
    if spends.len() != payment.nullifiers.len() || outputs.len() != payment.commitments.len() {
        return Err("witness count mismatch");
    }
    let claim = payment.claim()?;
    let program = payment_program(payment)?;
    // Avoid reallocating secret-filled buffers. Triton takes ownership of
    // its own copy. It can retain further trace copies until worker exit.
    let mut words = Zeroizing::new(PrivateWords(Vec::with_capacity(
        178 * spends.len() + 12 * outputs.len(),
    )));
    for spend in spends {
        spend.append_words(&mut words.0);
    }
    for output in outputs {
        output.append_words(&mut words.0);
    }
    let witness = NonDeterminism::from(words.0.as_slice());
    drop(words);
    triton_vm::prove(parameters, &claim, program, witness)
        .map_err(|_| "payment witness does not satisfy the native relation")
}

#[derive(Clone, PartialEq, Eq)]
pub struct Pool {
    tree: NoteTree,
    balance: u64,
    roots: BTreeMap<Digest, u32>,
    spent: BTreeSet<Digest>,
}

impl Default for Pool {
    fn default() -> Self {
        let tree = NoteTree::default();
        let roots = BTreeMap::from([(tree.root(), 0)]);
        Self {
            tree,
            balance: 0,
            roots,
            spent: BTreeSet::new(),
        }
    }
}

impl Pool {
    pub fn tree(&self) -> &NoteTree {
        &self.tree
    }

    pub fn balance(&self) -> u64 {
        self.balance
    }

    pub fn apply(&mut self, payment: &Payment, bytes: &[u8]) -> Result<(), &'static str> {
        let claim = payment.claim()?;
        if self.roots.get(&payment.root) != Some(&payment.occupied) {
            return Err("unknown root or occupied count");
        }
        let unique_nullifiers: BTreeSet<_> = payment.nullifiers.iter().copied().collect();
        let unique_commitments: BTreeSet<_> = payment.commitments.iter().copied().collect();
        if unique_nullifiers.len() != payment.nullifiers.len()
            || unique_commitments.len() != payment.commitments.len()
            || unique_nullifiers.iter().any(|nf| self.spent.contains(nf))
            || unique_commitments
                .iter()
                .any(|cm| self.tree.commitments.contains(cm))
        {
            return Err("duplicate commitment or spent nullifier");
        }
        let proof =
            crate::decode_proof_bytes(bytes).map_err(|_| "invalid bounded proof encoding")?;
        if !triton_vm::verify(payment_parameters(), &claim, &proof) {
            return Err("invalid payment proof");
        }
        let balance = self
            .balance
            .checked_add(payment.deposit)
            .and_then(|value| value.checked_sub(payment.withdrawal))
            .and_then(|value| value.checked_sub(payment.fee))
            .filter(|&value| value <= MAX_MONEY)
            .ok_or("invalid pool balance")?;
        let mut tree = self.tree.clone();
        for commitment in &payment.commitments {
            tree.append(*commitment)?;
        }
        self.roots.insert(tree.root(), tree.count());
        self.tree = tree;
        self.spent.extend(unique_nullifiers);
        self.balance = balance;
        Ok(())
    }
}

pub fn payment_demo() -> Result<u64, &'static str> {
    use crate::recovery::Receiver;
    let alice = Receiver::generate();
    let bob = Receiver::generate();
    let mut pool = Pool::default();
    let first = Note {
        value: 100,
        randomness: rand::random(),
        owner_lock: alice.recipient().owner_lock,
    };
    let mut deposit = Payment {
        action: Action::Deposit,
        root: pool.tree.root(),
        occupied: 0,
        nullifiers: vec![],
        commitments: vec![first.commitment()],
        deposit: 101,
        withdrawal: 0,
        fee: 1,
        effects: b"fake-funding-101".to_vec(),
    };
    encrypt_outputs(
        &mut deposit,
        std::slice::from_ref(&first),
        &[alice.recipient()],
    )?;
    let first = prove_and_apply(
        "deposit",
        &mut pool,
        &deposit,
        &[],
        &[first],
        &[(0, &alice)],
    )?
    .remove(0);
    let spend = alice.spend(first, 0, &pool.tree)?;
    let outputs = [
        Note {
            value: 90,
            randomness: rand::random(),
            owner_lock: bob.recipient().owner_lock,
        },
        Note {
            value: 9,
            randomness: rand::random(),
            owner_lock: alice.recipient().owner_lock,
        },
    ];
    let mut transfer = Payment {
        action: Action::Transfer,
        root: pool.tree.root(),
        occupied: pool.tree.count(),
        nullifiers: vec![spend.note.nullifier(spend.secret)],
        commitments: outputs.iter().map(Note::commitment).collect(),
        deposit: 0,
        withdrawal: 0,
        fee: 1,
        effects: b"fake-private-transfer".to_vec(),
    };
    encrypt_outputs(
        &mut transfer,
        &outputs,
        &[bob.recipient(), alice.recipient()],
    )?;
    let mut recovered = prove_and_apply(
        "transfer",
        &mut pool,
        &transfer,
        &[spend],
        &outputs,
        &[(0, &bob), (1, &alice)],
    )?;
    let note = recovered.remove(0);
    let change = recovered.remove(0);
    if change.value != 9 {
        return Err("incorrect recovered change");
    }
    let spend = bob.spend(note, 1, &pool.tree)?;
    let withdrawal = Payment {
        action: Action::Withdraw,
        root: pool.tree.root(),
        occupied: pool.tree.count(),
        nullifiers: vec![spend.note.nullifier(spend.secret)],
        commitments: vec![],
        deposit: 0,
        withdrawal: 89,
        fee: 1,
        effects: b"fake-public-withdrawal-recipient".to_vec(),
    };
    prove_and_apply("withdrawal", &mut pool, &withdrawal, &[spend], &[], &[])?;
    Ok(pool.balance)
}

pub(crate) fn encrypt_outputs(
    payment: &mut Payment,
    notes: &[Note],
    recipients: &[crate::recovery::Recipient],
) -> Result<(), &'static str> {
    if notes.len() != recipients.len()
        || notes.len() != payment.commitments.len()
        || notes
            .iter()
            .zip(&payment.commitments)
            .any(|(note, &cm)| note.commitment() != cm)
    {
        return Err("missing output recovery or mismatched commitment");
    }
    payment.claim()?;
    let context = payment.recovery_context();
    let records: Vec<_> = notes
        .iter()
        .zip(recipients)
        .enumerate()
        .map(|(index, (note, recipient))| {
            crate::recovery::seal(note, recipient, &context, index as u32)
        })
        .collect::<Result<_, _>>()?;
    let mut effects = (payment.effects.len() as u32).to_le_bytes().to_vec();
    effects.extend(&payment.effects);
    effects.extend((records.len() as u32).to_le_bytes());
    effects.extend(records.iter().flatten());
    if effects.len() > 4096 {
        return Err("encrypted output effects too large");
    }
    payment.effects = effects;
    Ok(())
}

fn prove_and_apply(
    label: &str,
    pool: &mut Pool,
    payment: &Payment,
    spends: &[Spend],
    outputs: &[Note],
    receivers: &[(u32, &crate::recovery::Receiver)],
) -> Result<Vec<Note>, &'static str> {
    let start = std::time::Instant::now();
    let proof = prove_payment(payment, spends, outputs)?;
    let proving_ms = start.elapsed().as_secs_f64() * 1000.0;
    let bytes = crate::encode_proof_bytes(&proof);
    let mut tampered = payment.clone();
    if let Some(last) = tampered.effects.last_mut() {
        *last ^= 1;
    }
    let before = pool.clone();
    if pool.apply(&tampered, &bytes).is_ok() || *pool != before {
        return Err("tampered effects accepted or mutated state");
    }
    let start = std::time::Instant::now();
    let recovered = apply_with_recovery(pool, payment, &bytes, receivers)?;
    let verify_apply_ms = start.elapsed().as_secs_f64() * 1000.0;
    if !payment.nullifiers.is_empty() {
        let before = pool.clone();
        if pool.apply(payment, &bytes).is_ok() || *pool != before {
            return Err("replayed payment accepted or mutated state");
        }
    }
    println!("{label}_native_proof_bytes: {}", bytes.len());
    println!("{label}_setup_and_proving_ms: {proving_ms:.3}");
    println!("{label}_verification_recovery_and_apply_ms: {verify_apply_ms:.3}");
    Ok(recovered)
}

fn apply_with_recovery(
    pool: &mut Pool,
    payment: &Payment,
    bytes: &[u8],
    receivers: &[(u32, &crate::recovery::Receiver)],
) -> Result<Vec<Note>, &'static str> {
    if receivers.len() != payment.commitments.len() {
        return Err("missing demo recipient acceptance");
    }
    let mut staged = pool.clone();
    staged.apply(payment, bytes)?;
    let notes = if payment.commitments.is_empty() {
        Vec::new()
    } else {
        crate::recovery::recover_outputs(payment, receivers)?
    };
    *pool = staged;
    Ok(notes)
}

/// Public test witnesses only, for identical cross-platform payment-proof exchange.
pub fn public_payment_fixture() -> (Payment, Vec<Spend>, Vec<Note>) {
    let secret = Digest::new([bfe!(1); 5]);
    let notes = [7, 8].map(|value| Note {
        value,
        randomness: Digest::new([bfe!(value); 5]),
        owner_lock: owner_lock(secret),
    });
    let mut tree = NoteTree::default();
    for note in &notes {
        tree.append(note.commitment())
            .expect("distinct fixture notes");
    }
    let spends: Vec<_> = notes
        .into_iter()
        .enumerate()
        .map(|(index, note)| Spend {
            note,
            secret,
            index: index as u32,
            path: tree.path(index as u32).expect("occupied fixture leaf"),
        })
        .collect();
    let outputs: Vec<_> = [13, 1]
        .into_iter()
        .map(|value| Note {
            value,
            randomness: Digest::new([bfe!(100 + value); 5]),
            owner_lock: owner_lock(Digest::new([bfe!(4); 5])),
        })
        .collect();
    let payment = Payment {
        action: Action::Transfer,
        root: tree.root(),
        occupied: tree.count(),
        nullifiers: spends
            .iter()
            .map(|spend| spend.note.nullifier(secret))
            .collect(),
        commitments: outputs.iter().map(Note::commitment).collect(),
        deposit: 0,
        withdrawal: 0,
        fee: 1,
        effects: b"public-cross-platform-fixture-v0".to_vec(),
    };
    (payment, spends, outputs)
}

/// Deterministic public witnesses whose roots chain through one note tree.
pub fn public_lifecycle_fixtures() -> [(Payment, Vec<Spend>, Vec<Note>); 3] {
    use crate::recovery::ENVELOPE_BYTES;

    let alice_secret = Digest::new([bfe!(1); 5]);
    let bob_secret = Digest::new([bfe!(2); 5]);
    let alice_lock = owner_lock(alice_secret);
    let bob_lock = owner_lock(bob_secret);
    let note = |value, randomness, lock| Note {
        value,
        randomness: Digest::new([bfe!(randomness); 5]),
        owner_lock: lock,
    };
    let effects = |outputs: usize| {
        let mut bytes = 0_u32.to_le_bytes().to_vec();
        bytes.extend((outputs as u32).to_le_bytes());
        bytes.resize(8 + outputs * ENVELOPE_BYTES, 0);
        bytes
    };

    let deposited = note(100, 101, alice_lock);
    let mut tree = NoteTree::default();
    let deposit = Payment {
        action: Action::Deposit,
        root: tree.root(),
        occupied: tree.count(),
        nullifiers: vec![],
        commitments: vec![deposited.commitment()],
        deposit: 101,
        withdrawal: 0,
        fee: 1,
        effects: effects(1),
    };
    tree.append(deposited.commitment())
        .expect("fixture commitment");

    let transfer_spend = Spend {
        note: deposited.clone(),
        secret: alice_secret,
        index: 0,
        path: tree.path(0).expect("fixture deposit leaf"),
    };
    let transferred = [note(90, 102, bob_lock), note(9, 103, alice_lock)];
    let transfer = Payment {
        action: Action::Transfer,
        root: tree.root(),
        occupied: tree.count(),
        nullifiers: vec![deposited.nullifier(alice_secret)],
        commitments: transferred.iter().map(Note::commitment).collect(),
        deposit: 0,
        withdrawal: 0,
        fee: 1,
        effects: effects(2),
    };
    for output in &transferred {
        tree.append(output.commitment())
            .expect("fixture commitment");
    }

    let withdrawal_spend = Spend {
        note: transferred[0].clone(),
        secret: bob_secret,
        index: 1,
        path: tree.path(1).expect("fixture transfer leaf"),
    };
    let withdrawal = Payment {
        action: Action::Withdraw,
        root: tree.root(),
        occupied: tree.count(),
        nullifiers: vec![transferred[0].nullifier(bob_secret)],
        commitments: vec![],
        deposit: 0,
        withdrawal: 89,
        fee: 1,
        effects: effects(0),
    };

    [
        (deposit, vec![], vec![deposited]),
        (transfer, vec![transfer_spend], transferred.into()),
        (withdrawal, vec![withdrawal_spend], vec![]),
    ]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fixed_profile_rejects_downgrades() {
        let parameters = payment_parameters();
        assert_eq!(parameters.fri_expansion_factor, 8);
        assert_eq!(parameters.num_collinearity_checks, 86);
        assert_eq!(parameters.security_level, 258);
        assert_eq!(triton_vm::fri::GRINDING_BITS, 16);
        let (_, claim, proof) = crate::sample_proof();
        assert!(!triton_vm::verify(parameters, &claim, &proof));
    }

    #[test]
    fn grinding_nonce_is_mandatory_and_bound() {
        use triton_vm::proof_item::ProofItem;
        use triton_vm::proof_stream::ProofStream;
        let (parameters, claim, proof) = crate::sample_proof();
        assert!(triton_vm::verify(parameters, &claim, &proof));
        let mut stream = ProofStream::try_from(&proof).unwrap();
        let index = stream
            .items
            .iter()
            .position(|item| matches!(item, ProofItem::GrindingNonce(_)))
            .unwrap();
        use triton_vm::error::{FriValidationError, VerificationError};
        let ProofItem::GrindingNonce(nonce) = stream.items[index] else {
            unreachable!()
        };
        // Changing the nonce must invalidate the proof even if the altered
        // value happens to meet the target. Also exercise the actual work
        // check, independently of the opening authentication failure.
        let mut rejected_work = false;
        for mask in [1, 2, 4, 8] {
            stream.items[index] = ProofItem::GrindingNonce(nonce ^ mask);
            let error = parameters
                .verify(&claim, &Proof::from(&stream))
                .unwrap_err();
            rejected_work |= matches!(
                error,
                VerificationError::FriValidationError(FriValidationError::InvalidGrindingNonce)
            );
        }
        assert!(rejected_work);
        stream.items.remove(index);
        assert!(!triton_vm::verify(
            parameters,
            &claim,
            &Proof::from(&stream)
        ));
    }

    // Exercise the fixed payment profile and reject the previous
    // verifier. A higher FRI setting alone cannot certify quantum soundness.
    #[test]
    #[ignore = "large offline payment proof, run in release mode"]
    fn measure_high_query_payment() {
        let (payment, spends, outputs) = public_payment_fixture();
        let parameters = payment_parameters();
        assert_eq!(parameters.num_collinearity_checks, 86);
        let proof = prove_with_parameters(parameters, &payment, &spends, &outputs).unwrap();
        let bytes = crate::encode_proof_bytes(&proof).len();
        eprintln!(
            "FRI expansion {}, queries {}, proof bytes {}, current limit {}",
            parameters.fri_expansion_factor,
            parameters.num_collinearity_checks,
            bytes,
            crate::MAX_PROOF_FILE_BYTES,
        );
        let claim = payment.claim().unwrap();
        assert!(triton_vm::verify(parameters, &claim, &proof));
        assert!(bytes <= crate::MAX_PROOF_FILE_BYTES);
        assert!(!triton_vm::verify(Stark::default(), &claim, &proof));
    }

    #[test]
    fn encrypted_fake_payment_lifecycle() {
        assert_eq!(payment_demo().unwrap(), 9);
    }

    #[test]
    fn public_lifecycle_fixtures_chain_exact_tree_roots() {
        let [deposit, transfer, withdrawal] = public_lifecycle_fixtures();
        let mut tree = NoteTree::default();
        assert!(matches!(deposit.0.action, Action::Deposit));
        assert_eq!((deposit.0.deposit, deposit.0.fee), (101, 1));
        assert_eq!((deposit.0.occupied, deposit.0.root), (0, tree.root()));
        assert_eq!(deposit.0.commitments, vec![deposit.2[0].commitment()]);
        tree.append(deposit.2[0].commitment()).unwrap();

        assert!(matches!(transfer.0.action, Action::Transfer));
        assert_eq!(
            (transfer.0.occupied, transfer.0.root),
            (tree.count(), tree.root())
        );
        assert_eq!(transfer.1[0].path, tree.path(0).unwrap());
        assert_eq!(
            transfer.0.nullifiers,
            vec![transfer.1[0].note.nullifier(transfer.1[0].secret)]
        );
        assert_eq!(
            transfer.2.iter().map(|note| note.value).collect::<Vec<_>>(),
            [90, 9]
        );
        for note in &transfer.2 {
            tree.append(note.commitment()).unwrap();
        }

        assert!(matches!(withdrawal.0.action, Action::Withdraw));
        assert_eq!(
            (withdrawal.0.occupied, withdrawal.0.root),
            (tree.count(), tree.root())
        );
        assert_eq!(withdrawal.1[0].index, 1);
        assert_eq!(withdrawal.1[0].path, tree.path(1).unwrap());
        assert_eq!((withdrawal.0.withdrawal, withdrawal.0.fee), (89, 1));
        assert!(withdrawal.2.is_empty());
        for payment in [deposit.0, transfer.0, withdrawal.0] {
            assert_eq!(
                payment.effects.len(),
                8 + payment.commitments.len() * crate::recovery::ENVELOPE_BYTES
            );
            assert_eq!(&payment.effects[..4], &[0; 4]);
            assert_eq!(
                u32::from_le_bytes(payment.effects[4..8].try_into().unwrap()) as usize,
                payment.commitments.len()
            );
            assert!(payment.effects[8..].iter().all(|&byte| byte == 0));
        }
    }

    #[test]
    fn failed_recipient_acceptance_keeps_original_pool_unchanged() {
        let receiver = crate::recovery::Receiver::generate();
        let note = Note {
            value: 7,
            randomness: rand::random(),
            owner_lock: receiver.recipient().owner_lock,
        };
        let mut pool = Pool::default();
        let mut payment = Payment {
            action: Action::Deposit,
            root: pool.tree.root(),
            occupied: 0,
            nullifiers: vec![],
            commitments: vec![note.commitment()],
            deposit: 7,
            withdrawal: 0,
            fee: 0,
            effects: b"fake-funding-7".to_vec(),
        };
        encrypt_outputs(
            &mut payment,
            std::slice::from_ref(&note),
            &[receiver.recipient()],
        )
        .unwrap();
        let proof = prove_payment(&payment, &[], std::slice::from_ref(&note)).unwrap();
        let bytes = crate::encode_proof_bytes(&proof);
        let before = pool.clone();
        let wrong_receiver = crate::recovery::Receiver::generate();
        for change in 0..4 {
            let mut malformed = payment.clone();
            match change {
                0 => {
                    malformed.effects.pop();
                }
                1 => malformed.effects.extend([0]),
                2 => malformed.effects[..4].copy_from_slice(&u32::MAX.to_le_bytes()),
                _ => malformed.effects.clear(),
            }
            assert!(crate::recovery::recover_outputs(&malformed, &[(0, &receiver)]).is_err());
        }
        assert!(crate::recovery::recover_outputs(&payment, &[(1, &receiver)]).is_err());
        assert!(
            crate::recovery::recover_outputs(&payment, &[(0, &receiver), (0, &receiver)]).is_err()
        );
        let mut missing = payment.clone();
        let offset = 4 + b"fake-funding-7".len();
        missing.effects[offset..offset + 4].copy_from_slice(&0_u32.to_le_bytes());
        missing.effects.truncate(offset + 4);
        let missing_proof = prove_payment(&missing, &[], &[note]).unwrap();
        assert!(apply_with_recovery(
            &mut pool,
            &missing,
            &crate::encode_proof_bytes(&missing_proof),
            &[(0, &receiver)]
        )
        .is_err());
        assert!(pool == before);
        assert!(apply_with_recovery(&mut pool, &payment, &bytes, &[(0, &wrong_receiver)]).is_err());
        assert!(pool == before);
        let recovered =
            apply_with_recovery(&mut pool, &payment, &bytes, &[(0, &receiver)]).unwrap();
        assert_eq!(recovered[0].value, 7);
        assert_eq!(pool.balance, 7);
    }

    #[test]
    fn output_recovery_failures_do_not_change_effects() {
        let (mut payment, _, notes) = public_payment_fixture();
        let before = payment.effects.clone();
        assert!(encrypt_outputs(&mut payment, &notes, &[]).is_err());
        assert_eq!(payment.effects, before);
        let receiver = crate::recovery::Receiver::generate();
        let recipients = [receiver.recipient(), receiver.recipient()];
        let mut changed = notes.clone();
        changed[0].value += 1;
        assert!(encrypt_outputs(&mut payment, &changed, &recipients).is_err());
        assert_eq!(payment.effects, before);
        payment.effects = vec![0; 2000];
        assert!(encrypt_outputs(&mut payment, &notes, &recipients).is_err());
        assert_eq!(payment.effects, vec![0; 2000]);
    }

    #[test]
    fn native_deposit_transfer_withdrawal_rejects_replay_and_changed_effects() {
        let (_, first) = fixture(100);
        let mut pool = Pool::default();
        let deposit = Payment {
            action: Action::Deposit,
            root: pool.tree.root(),
            occupied: 0,
            nullifiers: vec![],
            commitments: vec![first.note.commitment()],
            deposit: 101,
            withdrawal: 0,
            fee: 1,
            effects: b"fake-funding-101".to_vec(),
        };
        let proof = prove_payment(&deposit, &[], std::slice::from_ref(&first.note)).unwrap();
        let bytes = crate::encode_proof_bytes(&proof);
        pool.apply(&deposit, &bytes).unwrap();
        assert_eq!(pool.balance, 100);
        let before = pool.clone();
        assert!(pool.apply(&deposit, &bytes).is_err());
        assert!(pool == before);

        let mut alice = first;
        alice.path = pool.tree.path(0).unwrap();
        let bob_secret = Digest::new([bfe!(4); 5]);
        let bob_note = Note {
            value: 90,
            randomness: Digest::new([bfe!(5); 5]),
            owner_lock: owner_lock(bob_secret),
        };
        let change = Note {
            value: 9,
            randomness: Digest::new([bfe!(6); 5]),
            owner_lock: alice.note.owner_lock,
        };
        let transfer = Payment {
            action: Action::Transfer,
            root: pool.tree.root(),
            occupied: pool.tree.count(),
            nullifiers: vec![alice.note.nullifier(alice.secret)],
            commitments: vec![bob_note.commitment(), change.commitment()],
            deposit: 0,
            withdrawal: 0,
            fee: 1,
            effects: b"opaque-output-effects".to_vec(),
        };
        let proof = prove_payment(
            &transfer,
            std::slice::from_ref(&alice),
            &[bob_note.clone(), change],
        )
        .unwrap();
        let bytes = crate::encode_proof_bytes(&proof);
        println!("native_transfer_proof_bytes: {}", bytes.len());
        for changed in [0, 1, 2, 3] {
            let mut altered = transfer.clone();
            match changed {
                0 => altered.fee += 1,
                1 => altered.effects.push(1),
                2 => altered.commitments[0] = Digest::default(),
                _ => altered.occupied += 1,
            }
            let before = pool.clone();
            assert!(pool.apply(&altered, &bytes).is_err());
            assert!(pool == before);
        }
        let mut wrong_context = transfer.claim().unwrap();
        wrong_context.input[0] += bfe!(1);
        assert!(!triton_vm::verify(
            payment_parameters(),
            &wrong_context,
            &proof
        ));
        let mut wrong_version = transfer.claim().unwrap();
        wrong_version.input[8] += bfe!(1);
        assert!(!triton_vm::verify(
            payment_parameters(),
            &wrong_version,
            &proof
        ));
        pool.apply(&transfer, &bytes).unwrap();
        assert_eq!(pool.balance, 99);
        let before = pool.clone();
        assert!(pool.apply(&transfer, &bytes).is_err());
        assert!(pool == before);

        let bob = Spend {
            note: bob_note,
            secret: bob_secret,
            index: 1,
            path: pool.tree.path(1).unwrap(),
        };
        let withdrawal = Payment {
            action: Action::Withdraw,
            root: pool.tree.root(),
            occupied: pool.tree.count(),
            nullifiers: vec![bob.note.nullifier(bob.secret)],
            commitments: vec![],
            deposit: 0,
            withdrawal: 89,
            fee: 1,
            effects: b"fake-public-withdrawal-recipient".to_vec(),
        };
        let proof = prove_payment(&withdrawal, &[bob], &[]).unwrap();
        let mut depleted = pool.clone();
        depleted.balance = 89;
        let before = depleted.clone();
        assert!(depleted
            .apply(&withdrawal, &crate::encode_proof_bytes(&proof))
            .is_err());
        assert!(depleted == before);
        pool.apply(&withdrawal, &crate::encode_proof_bytes(&proof))
            .unwrap();
        assert_eq!(pool.balance, 9);
    }

    #[test]
    fn two_input_proof_and_all_shapes_enforce_duplicates_and_integer_totals() {
        let (mut tree, first) = fixture(7);
        let second_note = Note {
            value: 8,
            randomness: Digest::new([bfe!(20); 5]),
            owner_lock: first.note.owner_lock,
        };
        tree.append(second_note.commitment()).unwrap();
        let mut initial = first;
        initial.path = tree.path(0).unwrap();
        let spends = [
            initial,
            Spend {
                note: second_note,
                secret: Digest::new([bfe!(1); 5]),
                index: 1,
                path: tree.path(1).unwrap(),
            },
        ];
        for action in [Action::Deposit, Action::Transfer, Action::Withdraw] {
            let minimum_inputs = usize::from(action != Action::Deposit);
            let maximum_inputs = if action == Action::Deposit { 0 } else { 2 };
            let minimum_outputs = usize::from(action != Action::Withdraw);
            for inputs in minimum_inputs..=maximum_inputs {
                for count in minimum_outputs..=2 {
                    let total: u64 = spends[..inputs].iter().map(|spend| spend.note.value).sum();
                    let available = if action == Action::Deposit {
                        14
                    } else {
                        total - 1
                    };
                    let outputs: Vec<_> = (0..count)
                        .map(|index| Note {
                            value: if action == Action::Withdraw {
                                1
                            } else if index == 0 {
                                available - (count as u64 - 1)
                            } else {
                                1
                            },
                            randomness: Digest::new([bfe!(30 + index as u32); 5]),
                            owner_lock: spends[0].note.owner_lock,
                        })
                        .collect();
                    let payment = Payment {
                        action,
                        root: tree.root(),
                        occupied: tree.count(),
                        nullifiers: spends[..inputs]
                            .iter()
                            .map(|spend| spend.note.nullifier(spend.secret))
                            .collect(),
                        commitments: outputs.iter().map(Note::commitment).collect(),
                        deposit: if action == Action::Deposit { 15 } else { 0 },
                        withdrawal: if action == Action::Withdraw {
                            total - count as u64 - 1
                        } else {
                            0
                        },
                        fee: 1,
                        effects: b"shape-and-binding-test".to_vec(),
                    };
                    let private: Vec<_> = spends[..inputs]
                        .iter()
                        .flat_map(Spend::words)
                        .chain(outputs.iter().flat_map(Note::words))
                        .collect();
                    let program = payment_program(&payment).unwrap();
                    assert!(VM::run(
                        program.clone(),
                        payment.words().into(),
                        private.clone().into()
                    )
                    .is_ok());
                    for offset in [0, 8, 18, 20, 22, 29] {
                        let mut altered = payment.words();
                        altered[offset] += bfe!(1);
                        assert!(
                            VM::run(program.clone(), altered.into(), private.clone().into())
                                .is_err()
                        );
                    }
                    if inputs == 2 && count == 2 && action == Action::Transfer {
                        let proof = prove_payment(&payment, &spends, &outputs).unwrap();
                        let bytes = crate::encode_proof_bytes(&proof);
                        println!("native_two_input_proof_bytes: {}", bytes.len());
                        let decoded = crate::decode_proof_bytes(&bytes).unwrap();
                        assert!(triton_vm::verify(
                            payment_parameters(),
                            &payment.claim().unwrap(),
                            &decoded
                        ));
                    }
                }
            }
        }
        let mut duplicate = Payment {
            action: Action::Transfer,
            root: tree.root(),
            occupied: tree.count(),
            nullifiers: vec![spends[0].note.nullifier(spends[0].secret); 2],
            commitments: vec![],
            deposit: 0,
            withdrawal: 0,
            fee: 0,
            effects: vec![],
        };
        let first_output = spends[0].note.clone();
        let second_output = Note {
            randomness: Digest::new([bfe!(50); 5]),
            ..first_output.clone()
        };
        duplicate.commitments = vec![first_output.commitment(), second_output.commitment()];
        let private: Vec<_> = spends[0]
            .words()
            .into_iter()
            .chain(spends[0].words())
            .chain(first_output.words())
            .chain(second_output.words())
            .collect();
        assert!(VM::run(
            payment_program(&duplicate).unwrap(),
            duplicate.words().into(),
            private.into()
        )
        .is_err());
        duplicate.nullifiers = spends
            .iter()
            .map(|spend| spend.note.nullifier(spend.secret))
            .collect();
        duplicate.commitments = vec![first_output.commitment(); 2];
        duplicate.fee = 1;
        let private: Vec<_> = spends
            .iter()
            .flat_map(Spend::words)
            .chain(first_output.words())
            .chain(first_output.words())
            .collect();
        assert!(VM::run(
            payment_program(&duplicate).unwrap(),
            duplicate.words().into(),
            private.into()
        )
        .is_err());
        let mut pool = Pool::default();
        pool.roots.insert(tree.root(), tree.count());
        let before = pool.clone();
        assert!(pool.apply(&duplicate, &[]).is_err());
        assert!(pool == before);
        let (mut tree, spend) = fixture(MAX_MONEY);
        let second = Note {
            randomness: Digest::new([bfe!(51); 5]),
            ..spend.note.clone()
        };
        tree.append(second.commitment()).unwrap();
        let mut initial = spend;
        initial.path = tree.path(0).unwrap();
        let spends = [
            initial,
            Spend {
                note: second.clone(),
                secret: Digest::new([bfe!(1); 5]),
                index: 1,
                path: tree.path(1).unwrap(),
            },
        ];
        let payment = Payment {
            action: Action::Transfer,
            root: tree.root(),
            occupied: tree.count(),
            nullifiers: spends
                .iter()
                .map(|spend| spend.note.nullifier(spend.secret))
                .collect(),
            commitments: vec![spends[0].note.commitment(), second.commitment()],
            deposit: 0,
            withdrawal: 0,
            fee: 0,
            effects: vec![],
        };
        let private: Vec<_> = spends
            .iter()
            .flat_map(Spend::words)
            .chain(spends[0].note.words())
            .chain(second.words())
            .collect();
        assert!(VM::run(
            payment_program(&payment).unwrap(),
            payment.words().into(),
            private.into()
        )
        .is_err());
    }

    #[test]
    fn invalid_proof_keeps_pool_unchanged() {
        let (_, spend) = fixture(7);
        let payment = Payment {
            action: Action::Deposit,
            root: NoteTree::default().root(),
            occupied: 0,
            nullifiers: vec![],
            commitments: vec![spend.note.commitment()],
            deposit: 7,
            withdrawal: 0,
            fee: 0,
            effects: vec![],
        };
        let mut pool = Pool::default();
        let before = pool.clone();
        assert!(pool.apply(&payment, &[]).is_err());
        assert!(pool == before);
    }

    fn fixture(value: u64) -> (NoteTree, Spend) {
        let secret = Digest::new([bfe!(1); 5]);
        let note = Note {
            value,
            randomness: Digest::new([bfe!(2); 5]),
            owner_lock: owner_lock(secret),
        };
        let mut tree = NoteTree::default();
        tree.append(note.commitment()).unwrap();
        let spend = Spend {
            note,
            secret,
            index: 0,
            path: tree.path(0).unwrap(),
        };
        (tree, spend)
    }

    #[test]
    fn imbalanced_payment_fails_inside_vm() {
        let (_, spend) = fixture(7);
        let mut note = spend.note.clone();
        let mut payment = Payment {
            action: Action::Deposit,
            root: NoteTree::default().root(),
            occupied: 0,
            nullifiers: vec![],
            commitments: vec![note.commitment()],
            deposit: 7,
            withdrawal: 0,
            fee: 0,
            effects: vec![],
        };
        assert!(VM::run(
            payment_program(&payment).unwrap(),
            payment.words().into(),
            note.words().into()
        )
        .is_ok());
        note.value = 8;
        payment.commitments[0] = note.commitment();
        assert!(VM::run(
            payment_program(&payment).unwrap(),
            payment.words().into(),
            note.words().into()
        )
        .is_err());
    }

    #[test]
    fn note_ranges_and_membership_reject_malicious_witnesses() {
        let (tree, spend) = fixture(7);
        let public = note_claim(&tree, &spend).input;
        let private = spend.words();
        for offset in [2, 7, 12, 18] {
            let mut altered = private.clone();
            altered[offset] += bfe!(1);
            assert!(VM::run(note_program(), public.clone().into(), altered.into()).is_err());
        }
        for offset in [0, 1] {
            let mut altered = private.clone();
            altered[offset] = bfe!(4294967296u64);
            assert!(VM::run(note_program(), public.clone().into(), altered.into()).is_err());
        }
        let mut empty_index = private.clone();
        empty_index[17] = bfe!(1);
        assert!(VM::run(note_program(), public.clone().into(), empty_index.into()).is_err());
        for value in [0, MAX_MONEY + 1, u64::MAX] {
            let (tree, spend) = fixture(value);
            assert!(VM::run(
                note_program(),
                note_claim(&tree, &spend).input.into(),
                spend.words().into()
            )
            .is_err());
        }
        let (mut tree, first) = fixture(MAX_MONEY);
        assert!(VM::run(
            note_program(),
            note_claim(&tree, &first).input.into(),
            first.words().into()
        )
        .is_ok());
        let note = Note {
            value: 9,
            randomness: Digest::new([bfe!(3); 5]),
            owner_lock: first.note.owner_lock,
        };
        tree.append(note.commitment()).unwrap();
        let second = Spend {
            note,
            secret: first.secret,
            index: 1,
            path: tree.path(1).unwrap(),
        };
        assert!(VM::run(
            note_program(),
            note_claim(&tree, &second).input.into(),
            second.words().into()
        )
        .is_ok());
        let mut wrong_root = note_claim(&tree, &second).input;
        wrong_root[0] += bfe!(1);
        assert!(VM::run(note_program(), wrong_root.into(), second.words().into()).is_err());
    }

    #[test]
    fn wrong_owner_fails_inside_vm() {
        let secret = [1, 2, 3, 4, 5].map(|value| bfe!(value));
        let expected = hash(1, &secret);
        assert!(VM::run(
            ownership_program(),
            PublicInput::new(expected.values().to_vec()),
            NonDeterminism::from(secret),
        )
        .is_ok());
        let wrong_secret = [bfe!(9); 5];
        assert!(VM::run(
            ownership_program(),
            PublicInput::new(expected.values().to_vec()),
            NonDeterminism::from(wrong_secret),
        )
        .is_err());
    }

    #[test]
    fn invalid_note_path_fails_inside_vm() {
        let secret = Digest::new([bfe!(1); 5]);
        let note = Note {
            value: 7,
            randomness: Digest::new([bfe!(2); 5]),
            owner_lock: owner_lock(secret),
        };
        let mut tree = NoteTree::default();
        tree.append(note.commitment()).unwrap();
        let mut spend = Spend {
            note,
            secret,
            index: 0,
            path: tree.path(0).unwrap(),
        };
        let claim = note_claim(&tree, &spend);
        assert!(VM::run(
            note_program(),
            claim.input.clone().into(),
            spend.words().into()
        )
        .is_ok());
        spend.path[0] = Digest::new([bfe!(99); 5]);
        assert!(VM::run(note_program(), claim.input.into(), spend.words().into(),).is_err());
    }
}
