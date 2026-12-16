//! Candidate note recovery for disposable tests, not an audited privacy protocol.
use crate::payment::{owner_lock, Note, NoteTree, Payment, Spend, EXPERIMENT_ID, MAX_MONEY};
use aes_gcm::{
    aead::{Aead, Generate, KeyInit, Payload},
    Aes256Gcm, Nonce,
};
use hkdf::Hkdf;
use ml_kem::{
    ml_kem_768::Ciphertext, Decapsulate, DecapsulationKey768, Encapsulate, EncapsulationKey768,
    Kem, KeyExport, MlKem768, Seed,
};
use sha2::Sha256;
use triton_vm::prelude::*;
use zeroize::Zeroizing;

pub const ENVELOPE_BYTES: usize = 1204;
pub const SECRET_BYTES: usize = 104;
pub const RECIPIENT_BYTES: usize = 1224;
pub const NOTE_BYTES: usize = 88;
pub const NOTE_INFO_BYTES: usize = 88;
const OWNER_SECRET_BYTES: usize = 40;
const KEM_BYTES: usize = 1088;
const NONCE_BYTES: usize = 12;
const SUITE: &[u8] = b"OLC-PQSH-note-MLKEM768-HKDFSHA256-AES256GCM-v0";

pub struct Receiver {
    owner_secret: Zeroizing<[u64; 5]>,
    decapsulation_key: DecapsulationKey768,
}

pub struct Recipient {
    pub owner_lock: Digest,
    pub encapsulation_key: EncapsulationKey768,
}

impl Recipient {
    pub fn from_bytes(bytes: &[u8]) -> Result<Self, &'static str> {
        if bytes.len() != RECIPIENT_BYTES {
            return Err("invalid recipient size");
        }
        let mut words = [BFieldElement::new(0); 5];
        for (i, word) in words.iter_mut().enumerate() {
            let value = u64::from_le_bytes(bytes[i * 8..i * 8 + 8].try_into().unwrap());
            if value >= BFieldElement::P {
                return Err("noncanonical recipient owner lock");
            }
            *word = BFieldElement::new(value);
        }
        let encoded = bytes[OWNER_SECRET_BYTES..]
            .try_into()
            .map_err(|_| "invalid encapsulation key size")?;
        Ok(Self {
            owner_lock: Digest::new(words),
            encapsulation_key: EncapsulationKey768::new(&encoded)
                .map_err(|_| "invalid encapsulation key")?,
        })
    }
}

impl Receiver {
    pub fn generate() -> Self {
        Self {
            owner_secret: Zeroizing::new(
                rand::random::<Digest>().values().map(|word| word.value()),
            ),
            decapsulation_key: MlKem768::generate_keypair().0,
        }
    }

    pub fn recipient(&self) -> Recipient {
        Recipient {
            owner_lock: owner_lock(self.owner_secret()),
            encapsulation_key: self.decapsulation_key.encapsulation_key().clone(),
        }
    }

    fn owner_secret(&self) -> Digest {
        Digest::new(std::array::from_fn(|i| {
            BFieldElement::new(self.owner_secret[i])
        }))
    }

    /// Serialize only the fixed recoverable wallet secret representation.
    pub fn secret_bytes(&self) -> Zeroizing<[u8; SECRET_BYTES]> {
        let mut bytes = Zeroizing::new([0; SECRET_BYTES]);
        for (i, word) in self.owner_secret.iter().enumerate() {
            bytes[i * 8..(i + 1) * 8].copy_from_slice(&word.to_le_bytes());
        }
        let seed = Zeroizing::new(
            self.decapsulation_key
                .to_seed()
                .expect("receiver keys are generated from a seed"),
        );
        bytes[OWNER_SECRET_BYTES..].copy_from_slice(seed.as_slice());
        bytes
    }

    /// Restore a receiver from canonical owner-secret words and its ML-KEM seed.
    pub fn from_secret_bytes(bytes: &[u8]) -> Result<Self, &'static str> {
        if bytes.len() != SECRET_BYTES {
            return Err("invalid receiver secret size");
        }
        let mut words = Zeroizing::new([0_u64; 5]);
        for (i, word) in words.iter_mut().enumerate() {
            let value = u64::from_le_bytes(
                bytes[i * 8..(i + 1) * 8]
                    .try_into()
                    .expect("fixed-width owner secret word"),
            );
            if value >= BFieldElement::P {
                return Err("noncanonical owner secret");
            }
            *word = value;
        }
        let seed = Zeroizing::new(
            Seed::try_from(&bytes[OWNER_SECRET_BYTES..]).map_err(|_| "invalid ML-KEM seed size")?,
        );
        Ok(Self {
            owner_secret: words,
            decapsulation_key: DecapsulationKey768::from_seed(*seed),
        })
    }

    pub fn recipient_bytes(&self) -> [u8; RECIPIENT_BYTES] {
        let recipient = self.recipient();
        let mut bytes = [0; RECIPIENT_BYTES];
        for (i, word) in recipient.owner_lock.values().iter().enumerate() {
            bytes[i * 8..(i + 1) * 8].copy_from_slice(&word.value().to_le_bytes());
        }
        let encoded_key = recipient.encapsulation_key.to_bytes();
        bytes[OWNER_SECRET_BYTES..].copy_from_slice(encoded_key.as_slice());
        bytes
    }

    pub fn spend(&self, note: Note, index: u32, tree: &NoteTree) -> Result<Spend, &'static str> {
        Ok(Spend {
            note,
            secret: self.owner_secret(),
            index,
            path: tree.path(index)?,
        })
    }

    pub(crate) fn spend_recovered(
        &self,
        bytes: &[u8],
        index: u32,
        path: [Digest; crate::payment::TREE_DEPTH],
    ) -> Result<Spend, &'static str> {
        let note = decode_note(bytes)?;
        if note.owner_lock != owner_lock(self.owner_secret()) {
            return Err("recovered note is not owned by receiver");
        }
        Ok(Spend {
            note,
            secret: self.owner_secret(),
            index,
            path,
        })
    }
}

fn encode_note(note: &Note) -> Zeroizing<Vec<u8>> {
    let mut bytes = Zeroizing::new(Vec::with_capacity(NOTE_BYTES));
    bytes.extend(note.value.to_le_bytes());
    for digest in [note.randomness, note.owner_lock] {
        for word in digest.values() {
            bytes.extend(word.value().to_le_bytes());
        }
    }
    bytes
}

pub fn encode_recovered_note(note: &Note) -> Zeroizing<[u8; NOTE_BYTES]> {
    let encoded = encode_note(note);
    let mut bytes = Zeroizing::new([0; NOTE_BYTES]);
    bytes.copy_from_slice(&encoded);
    bytes
}

/// Return confidential wallet metadata for a canonical note owned by this receiver.
/// The output is value followed by the five-word commitment and nullifier.
pub fn note_info(
    receiver: &Receiver,
    bytes: &[u8],
) -> Result<Zeroizing<[u8; NOTE_INFO_BYTES]>, &'static str> {
    let note = decode_note(bytes)?;
    if note.owner_lock != owner_lock(receiver.owner_secret()) {
        return Err("recovered note is not owned by receiver");
    }

    let mut info = Zeroizing::new([0_u8; NOTE_INFO_BYTES]);
    info[..8].copy_from_slice(&note.value.to_le_bytes());
    for (i, word) in note.commitment().values().iter().enumerate() {
        info[8 + i * 8..16 + i * 8].copy_from_slice(&word.value().to_le_bytes());
    }
    for (i, word) in note
        .nullifier(receiver.owner_secret())
        .values()
        .iter()
        .enumerate()
    {
        info[48 + i * 8..56 + i * 8].copy_from_slice(&word.value().to_le_bytes());
    }
    Ok(info)
}

fn decode_note(bytes: &[u8]) -> Result<Note, &'static str> {
    if bytes.len() != 88 {
        return Err("invalid recovered note");
    }
    let words = Zeroizing::new(
        bytes
            .as_chunks::<8>()
            .0
            .iter()
            .map(|chunk| u64::from_le_bytes(*chunk))
            .collect::<Vec<_>>(),
    );
    if !(1..=MAX_MONEY).contains(&words[0])
        || words[1..].iter().any(|&word| word >= BFieldElement::P)
    {
        return Err("invalid recovered note");
    }
    Ok(Note {
        value: words[0],
        randomness: Digest::new(std::array::from_fn(|i| bfe!(words[1 + i]))),
        owner_lock: Digest::new(std::array::from_fn(|i| bfe!(words[6 + i]))),
    })
}

fn aad(
    context: &[u8],
    index: u32,
    commitment: Digest,
    kem: &[u8],
) -> Result<Vec<u8>, &'static str> {
    if context.len() > 4096 {
        return Err("recovery context too large");
    }
    let mut bytes = SUITE.to_vec();
    bytes.extend(EXPERIMENT_ID);
    bytes.extend(0_u32.to_le_bytes());
    bytes.extend((context.len() as u32).to_le_bytes());
    bytes.extend(context);
    bytes.extend(index.to_le_bytes());
    for word in commitment.values() {
        bytes.extend(word.value().to_le_bytes());
    }
    bytes.extend(kem);
    Ok(bytes)
}

fn key(shared: &[u8], aad: &[u8], recipient: &Recipient) -> Zeroizing<[u8; 32]> {
    let mut info = aad.to_vec();
    for word in recipient.owner_lock.values() {
        info.extend(word.value().to_le_bytes());
    }
    info.extend(recipient.encapsulation_key.to_bytes());
    let mut key = Zeroizing::new([0; 32]);
    Hkdf::<Sha256>::new(Some(b"OLC-PQSH-note-kdf-v0"), shared)
        .expand(&info, key.as_mut())
        .expect("32-byte HKDF output");
    key
}

fn encrypt_record(
    plaintext: &[u8],
    recipient: &Recipient,
    commitment: Digest,
    context: &[u8],
    index: u32,
) -> Result<Vec<u8>, &'static str> {
    let (kem, shared) = recipient.encapsulation_key.encapsulate();
    let shared = Zeroizing::new(shared);
    let aad = aad(context, index, commitment, kem.as_slice())?;
    let key = key(shared.as_slice(), &aad, recipient);
    let cipher = Aes256Gcm::new_from_slice(key.as_ref()).expect("32-byte key");
    let nonce = Nonce::generate();
    let ciphertext = cipher
        .encrypt(
            &nonce,
            Payload {
                msg: plaintext,
                aad: &aad,
            },
        )
        .map_err(|_| "note encryption failed")?;
    Ok([kem.as_slice(), nonce.as_slice(), ciphertext.as_slice()].concat())
}

pub fn seal(
    note: &Note,
    recipient: &Recipient,
    context: &[u8],
    index: u32,
) -> Result<Vec<u8>, &'static str> {
    let plaintext = encode_note(note);
    encrypt_record(&plaintext, recipient, note.commitment(), context, index)
}

pub fn recover(
    receiver: &Receiver,
    commitment: Digest,
    envelope: &[u8],
    context: &[u8],
    index: u32,
) -> Result<Note, &'static str> {
    recover_with_key(&receiver.decapsulation_key, &receiver.recipient(), commitment, envelope, context, index)
}

fn recover_with_key(
    dk: &DecapsulationKey768,
    recipient: &Recipient,
    commitment: Digest,
    envelope: &[u8],
    context: &[u8],
    index: u32,
) -> Result<Note, &'static str> {
    if envelope.len() != ENVELOPE_BYTES {
        return Err("invalid recovery envelope size");
    }
    let kem: Ciphertext = envelope[..KEM_BYTES]
        .try_into()
        .expect("fixed-size KEM ciphertext");
    let shared = Zeroizing::new(dk.decapsulate(&kem));
    let aad = aad(context, index, commitment, kem.as_slice())?;
    let key = key(shared.as_slice(), &aad, recipient);
    let cipher = Aes256Gcm::new_from_slice(key.as_ref()).expect("32-byte key");
    let nonce =
        Nonce::try_from(&envelope[KEM_BYTES..KEM_BYTES + NONCE_BYTES]).expect("12-byte nonce");
    let plaintext = Zeroizing::new(
        cipher
            .decrypt(
                &nonce,
                Payload {
                    msg: &envelope[KEM_BYTES + NONCE_BYTES..],
                    aad: &aad,
                },
            )
            .map_err(|_| "note recovery failed")?,
    );
    let note = decode_note(&plaintext)?;
    if note.owner_lock != recipient.owner_lock || note.commitment() != commitment {
        return Err("recovered note is not owned or does not match commitment");
    }
    Ok(note)
}

fn recovery_records(payment: &Payment) -> Result<(Vec<u8>, &[[u8; ENVELOPE_BYTES]]), &'static str> {
    payment.claim()?;
    let effects = &payment.effects;
    let read_length = |offset: usize| -> Result<usize, &'static str> {
        let word = effects
            .get(offset..offset + 4)
            .ok_or("invalid encrypted effects framing")?;
        Ok(u32::from_le_bytes(word.try_into().expect("four bytes")) as usize)
    };
    let length = read_length(0)?;
    if length > effects.len().saturating_sub(8) {
        return Err("invalid encrypted effects framing");
    }
    let count = read_length(4 + length)?;
    if count != payment.commitments.len()
        || count > 2
        || effects.len() != 8 + length + count * ENVELOPE_BYTES
    {
        return Err("missing or malformed output recovery");
    }
    let mut base = payment.clone();
    base.effects = effects[4..4 + length].to_vec();
    let context = base.recovery_context();
    let records = effects[8 + length..].as_chunks::<ENVELOPE_BYTES>().0;
    Ok((context, records))
}

/// The viewing key never receives owner secret words. With the pinned
/// ml-kem zeroize feature the expanded key is scrubbed on drop.
pub struct IncomingKey {
    recipient: Recipient,
    dk: DecapsulationKey768,
}

impl IncomingKey {
    pub fn new(recipient: Recipient, seed: &[u8]) -> Result<Self, &'static str> {
        let seed = Zeroizing::new(Seed::try_from(seed).map_err(|_| "invalid viewing seed")?);
        let dk = DecapsulationKey768::from_seed(*seed);
        if dk.encapsulation_key().to_bytes() != recipient.encapsulation_key.to_bytes() {
            return Err("viewing key mismatch");
        }
        Ok(Self { recipient, dk })
    }

    pub fn value(&self, payment: &Payment, index: u32) -> Result<u64, &'static str> {
        let (context, records) = recovery_records(payment)?;
        let record = records.get(index as usize).ok_or("invalid viewing index")?;
        let note = recover_with_key(
            &self.dk, &self.recipient, payment.commitments[index as usize], record, &context, index,
        )?;
        Ok(note.value)
    }
}

/// Client-side recovery from exact final effects. This is not a consensus rule.
pub fn recover_outputs(
    payment: &Payment,
    receivers: &[(u32, &Receiver)],
) -> Result<Vec<Note>, &'static str> {
    let (context, records) = recovery_records(payment)?;
    let count = records.len();
    let mut seen = [false; 2];
    let mut notes = Vec::new();
    for &(index, receiver) in receivers {
        let index = index as usize;
        if index >= count || seen[index] {
            return Err("invalid or duplicate output recovery index");
        }
        seen[index] = true;
        notes.push(recover(
            receiver,
            payment.commitments[index],
            &records[index],
            &context,
            index as u32,
        )?);
    }
    Ok(notes)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(input: &str) -> Vec<u8> {
        input
            .as_bytes()
            .as_chunks::<2>()
            .0
            .iter()
            .map(|pair| u8::from_str_radix(std::str::from_utf8(pair).unwrap(), 16).unwrap())
            .collect()
    }

    #[test]
    fn decode_note_rejects_noncanonical_randomness_and_owner_lock_words() {
        let mut canonical = [0_u8; NOTE_BYTES];
        canonical[..8].copy_from_slice(&1_u64.to_le_bytes());
        assert!(decode_note(&canonical).is_ok());

        for offset in [48, 8, 16, 24, 32, 40, 56, 64, 72, 80] {
            let mut malformed = canonical;
            malformed[offset..offset + 8].copy_from_slice(&BFieldElement::P.to_le_bytes());
            assert!(
                decode_note(&malformed).is_err(),
                "decode_note accepted noncanonical field word at byte offset {offset}"
            );
        }
    }

    #[test]
    fn published_primitive_vectors() {
        // RFC 5869 Appendix A.1.
        let mut output = [0; 42];
        Hkdf::<Sha256>::new(Some(&hex("000102030405060708090a0b0c")), &[0x0b; 22])
            .expand(&hex("f0f1f2f3f4f5f6f7f8f9"), &mut output)
            .unwrap();
        assert_eq!(
            output.as_slice(),
            hex(concat!(
                "3cb25f25faacd57a90434f64d0362f2a",
                "2d2d0a90cf1a5a4c5db02d56ecc4c5bf",
                "34007208d5b887185865"
            ))
        );

        // NIST CAVS gcmEncryptExtIV256.rsp, first vector; upstream aes-gcm tests.
        let key = hex("b52c505a37d78eda5dd34f20c22540ea1b58963cf8e5bf8ffa85f9f2492505b4");
        let nonce = Nonce::try_from(hex("516c33929df5a3284ff463d7").as_slice()).unwrap();
        let cipher = Aes256Gcm::new_from_slice(&key).unwrap();
        assert_eq!(
            cipher.encrypt(&nonce, b"".as_ref()).unwrap(),
            hex("bdc1ac884d332457a1d2664f168c76f0")
        );

        // NIST ACVP-Server 975de31eb83d87039ec88934fdc47d8c312b892d:
        // ML-KEM-encapDecap-FIPS203-tr1, tgId 6, tcId 96 (seed-format decapsulation).
        let seed = hex(concat!(
            "2F9325677156319738D9512406F4135275DDCEEB7025C273C230C5AA3598F06E",
            "95AE7B26B8B6985DE3E83441745D6A8424B273DD58B16AABB9DD1D0AB4157F6D"
        ));
        let dk = DecapsulationKey768::from_seed(seed.as_slice().try_into().unwrap());
        let ciphertext = hex(concat!(
            "62EE322DF533E03D53EDBFD1DDB2AEBB7FE10FB570D6EE749A90C19CEC565F2A0806C203BA97CA29ACADA7A80F7DE3E7",
            "5033A3A926B99778D620786D4A2464BD1B37DF380A1E5B663B5260FE0043D65BA8CC741A7A749BDD1DC34FF431B65450",
            "AF8A757A053CDCCB4734C4F85F4E90CA9817CC21676B5ECA6897DF43870CC388C75A1A53604C3203FAB810D5435219C7",
            "722582B335835CC6E34D265E4ABF2C5BBBFE2A3B72EA1E1B89F4B697869F7442D774D111641B29BBC04C46255B9EFBF3",
            "6D9F81A041D8AF79DC5C181764AF197CE54784695E9F4679DB4C66385538E86CA41F6BADB9C2BAD316CD0DDCE6B6BA1D",
            "D8BFDA61F8BDCDE50C3C087E1A115B00346EDFEBF14C15395E5D13B6CBBCCA7E2DC1C108D31645EBB931258B4262B98F",
            "A2B965450A21378B452C646FA2E7588C0A800F893C60406627694C205566EFC2A20E7B497F7B8CD364195ADF37C416E5",
            "912E5E383A24B6F9CF8686EF52F448FC93DC0958EB712F534A7A3BADE31283DE18B43ECC43792B0DB961364349299817",
            "7D57E1184A7AA910E58EECA2B8BAB610193D13130943169C8AFDC09FA47B4FA0E9DEDB38C75C0BF4BF4734DB4CC82D59",
            "2874C8D5ED65A94CDF5D8BB2198D961E9F16B7CD465265AE32CF991742694F624E9556F894EC24372C606259A50FCFA5",
            "ED665FB1C8C7469DD7AC6454D326395D64D5C9EE40487F6441A061022B8E674E57505B2092DF23562D13580D9134DA5D",
            "596EAB0EBCD504343448B9ED8E8652AD3BE54EA662F60B1156E29532C3819FF024CA31C5A458130587EAD2709B32F7D7",
            "A8BC9EE957F4E09B63323EA162C680FB8E0CAF6B5871DADB3CAAF346FBACE925EB010255FF73CAC1590F91C9B99ECD2D",
            "E5EBED678208CF0B0733E3447F4AE36D0FCE84A88C18F99A7A6F9D097B9B53567B1E4FFCADE4EAAB8FFEE584D8C6BB21",
            "5C5C5E51D76CD5667FA06C6F5BBA888C00EF7E85424DD581A03AD8ADB1DD2A85BFC819DB775C300D0C6CA48C4975AF42",
            "7392C9D10CA3C03A336754E13EE8BE5C107F260F3D40C6AC13AB69E1F5AFC53748E7D55D6C9865581DE25AA33F29B56C",
            "F57439491164BB864B8476F943AF8B679190C95E4A235065F29C5A28E211E8EF068E5180F34E954E89696179A9D06716",
            "1E661E80E09E0245A73B07377BA03D74A3E7882139EA1F0C18B52BFFF22F3EA1AAB9FE617DCDBFD378383A7EC169B14A",
            "42D5D4A211809FAFBB2399C73951567143CF47CC93982BF0325D509B42F7FACA19A662A798FF76C11F938EE4BD0B3789",
            "EA48F7C2A47297CD07CF36925A5262354C2DE423E6CEB93C6FF9352B63CC973BD7DE1E29267AC1C7E225C58E1D534B13",
            "4042C3749E7F3354D918DC9154BD7041820E5A95D17C992A7319B184819D2159A2DA8C49F8F7BDE47B95DF262CBA57B4",
            "4E40DD714065D21EB92181DE1B7C9B30F2760BA32F7F4C0D3E046F0163583D25B9B64381CCD44AE6BE77B4BF5D56075E",
            "01FCC985D4ACCB569374F36DBD5F4683609F499F53963B7E9421BBD10B223285",
        ));
        let ciphertext: Ciphertext = ciphertext.as_slice().try_into().unwrap();
        assert_eq!(
            dk.decapsulate(&ciphertext).as_slice(),
            hex("0039695F071CBE88D820BF4483D060C2D217ED1B7B6F48616EA21368FA2F76CB")
        );
    }

    #[test]
    fn recovery_requires_correct_receiver_and_authenticated_context() {
        let receiver = Receiver::generate();
        let recipient = receiver.recipient();
        let note = Note {
            value: 7,
            randomness: rand::random(),
            owner_lock: recipient.owner_lock,
        };
        let context = b"disposable-test-payment-context";
        let envelope = seal(&note, &recipient, context, 0).unwrap();
        assert_eq!(envelope.len(), ENVELOPE_BYTES);
        assert_ne!(envelope, seal(&note, &recipient, context, 0).unwrap());
        let recovered = recover(&receiver, note.commitment(), &envelope, context, 0).unwrap();
        assert_eq!(recovered.commitment(), note.commitment());
        assert!(recover(
            &Receiver::generate(),
            note.commitment(),
            &envelope,
            context,
            0
        )
        .is_err());
        assert!(recover(
            &receiver,
            note.commitment(),
            &envelope,
            b"changed-context",
            0
        )
        .is_err());
        assert!(recover(&receiver, note.commitment(), &envelope, context, 1).is_err());
        assert!(recover(&receiver, Digest::default(), &envelope, context, 0).is_err());
        for offset in [0, KEM_BYTES, KEM_BYTES + NONCE_BYTES, ENVELOPE_BYTES - 1] {
            let mut tampered = envelope.clone();
            tampered[offset] ^= 1;
            assert!(recover(&receiver, note.commitment(), &tampered, context, 0).is_err());
        }
        for length in [0, ENVELOPE_BYTES - 1, ENVELOPE_BYTES + 1] {
            assert!(recover(&receiver, note.commitment(), &vec![0; length], context, 0).is_err());
        }
        assert!(seal(&note, &recipient, &vec![0; 4097], 0).is_err());
        assert!(recover(&receiver, note.commitment(), &envelope, &vec![0; 4097], 0).is_err());
    }

    #[test]
    fn authenticated_plaintext_still_requires_valid_owned_commitment() {
        let receiver = Receiver::generate();
        let recipient = receiver.recipient();
        let note = Note {
            value: 7,
            randomness: rand::random(),
            owner_lock: recipient.owner_lock,
        };
        let context = b"forged-opening-test";
        let mut plaintext = encode_note(&note);
        plaintext[8..16].copy_from_slice(&BFieldElement::P.to_le_bytes());
        let forged = encrypt_record(&plaintext, &recipient, note.commitment(), context, 0).unwrap();
        assert!(recover(&receiver, note.commitment(), &forged, context, 0).is_err());
        plaintext = encode_note(&note);
        plaintext[0..8].copy_from_slice(&8_u64.to_le_bytes());
        let forged = encrypt_record(&plaintext, &recipient, note.commitment(), context, 0).unwrap();
        assert!(recover(&receiver, note.commitment(), &forged, context, 0).is_err());
        for value in [0, MAX_MONEY + 1, u64::MAX] {
            let forged_note = Note {
                value,
                ..note.clone()
            };
            let forged = seal(&forged_note, &recipient, context, 0).unwrap();
            assert!(recover(&receiver, forged_note.commitment(), &forged, context, 0).is_err());
        }
        let unowned = Note {
            owner_lock: Receiver::generate().recipient().owner_lock,
            ..note
        };
        let forged = seal(&unowned, &recipient, context, 0).unwrap();
        assert!(recover(&receiver, unowned.commitment(), &forged, context, 0).is_err());
    }
}
