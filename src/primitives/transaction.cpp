// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2014 The Bitcoin developers
// Copyright (c) 2015-2021 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php.

#include "primitives/transaction.h"

#include "hash.h"
#include <pqtransaction.h>
#include "tinyformat.h"
#include "utilstrencodings.h"
#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
#include <pqshielded.h>
#endif

std::string BaseOutPoint::ToStringShort() const
{
    return strprintf("%s-%u", hash.ToString().substr(0,64), n);
}

std::string COutPoint::ToString() const
{
    return strprintf("COutPoint(%s, %u)", hash.ToString().substr(0,10), n);
}

std::string SaplingOutPoint::ToString() const
{
    return strprintf("SaplingOutPoint(%s, %u)", hash.ToString().substr(0, 10), n);
}


CTxIn::CTxIn(COutPoint prevoutIn, CScript scriptSigIn, uint32_t nSequenceIn)
{
    prevout = prevoutIn;
    scriptSig = scriptSigIn;
    nSequence = nSequenceIn;
}

CTxIn::CTxIn(uint256 hashPrevTx, uint32_t nOut, CScript scriptSigIn, uint32_t nSequenceIn)
{
    prevout = COutPoint(hashPrevTx, nOut);
    scriptSig = scriptSigIn;
    nSequence = nSequenceIn;
}

std::string CTxIn::ToString() const
{
    std::string str;
    str += "CTxIn(";
    str += prevout.ToString();
    if (prevout.IsNull())
        str += strprintf(", coinbase %s", HexStr(scriptSig));
    else
        str += strprintf(", scriptSig=%s", HexStr(scriptSig).substr(0, 24));
    if (nSequence != std::numeric_limits<unsigned int>::max())
        str += strprintf(", nSequence=%u", nSequence);
    str += ")";
    return str;
}

CTxOut::CTxOut(const CAmount& nValueIn, CScript scriptPubKeyIn)
{
    nValue = nValueIn;
    scriptPubKey = scriptPubKeyIn;
    nRounds = -10;
}

uint256 CTxOut::GetHash() const
{
    return SerializeHash(*this);
}

std::string CTxOut::ToString() const
{
    return strprintf("CTxOut(nValue=%d.%08d, scriptPubKey=%s)", nValue / COIN, nValue % COIN, HexStr(scriptPubKey).substr(0,30));
}

CMutableTransaction::CMutableTransaction() : nVersion(CTransaction::CURRENT_VERSION), nType(CTransaction::TxType::NORMAL), nLockTime(0) {}
CMutableTransaction::CMutableTransaction(const CTransaction& tx) : vin(tx.vin), vout(tx.vout), nVersion(tx.nVersion), nType(tx.nType), nLockTime(tx.nLockTime), sapData(tx.sapData), extraPayload(tx.extraPayload) {}

namespace {
template <typename Tx>
bool WitnessTransaction(const Tx& tx)
{
    return tx.nVersion == 3 && tx.nType == CTransaction::PQ && tx.extraPayload &&
           tx.extraPayload->size() >= 3 && (*tx.extraPayload)[0] == 2 && pq::WitnessMode((*tx.extraPayload)[1]);
}

// Do not hash a second serialized transaction with a truncated payload.
// A dedicated tag separates the stripped ID from ordinary wire hashes.
template <typename Tx>
uint256 TransactionID(const Tx& tx)
{
    if (!WitnessTransaction(tx)) return SerializeHash(tx);
    CHashWriter writer(SER_GETHASH, 0);
    const auto& bytes = *tx.extraPayload;
    const auto mode = bytes[1];
    writer << std::string(mode == pq::TRANSFER ? "OLC/PQ/transfer/txid/v2" : "OLC/PQ/operation/txid/v2")
           << tx.nVersion << tx.nType
           << tx.vin << tx.vout << tx.nLockTime << tx.sapData
           << bytes[0] << mode << bytes[2];
    if (mode != pq::TRANSFER) {
        // The operation follows the fixed-width fee witnesses. Its canonical
        // CompactSize length is part of the ID. Only role signatures at the
        // end of the data are excluded. Check bounds even for malformed txs
        // since the constructor hashes before consensus validation.
        const size_t start = 3 + pq::AUTH_SIZE * bytes[2];
        if (!bytes[2] || bytes[2] > pq::MAX_INPUTS || start >= bytes.size()) return SerializeHash(tx);
        const size_t prefix = bytes[start] < 253 ? 1 : 3;
        if (bytes[start] > 253 || bytes.size() <= start + prefix) return SerializeHash(tx);
        const size_t size = prefix == 1 ? bytes[start] : (bytes[start + 1] | (bytes[start + 2] << 8));
        if (size != bytes.size() - start - prefix || (prefix == 3 && size < 253)) return SerializeHash(tx);
        size_t signatures = mode == pq::GOVERNANCE_CAST ? 1 : 0;
        if (mode == pq::MASTERNODE) {
            if (size < 2 || bytes[start + prefix] != 1) return SerializeHash(tx);
            switch (static_cast<pqmn::Action>(bytes[start + prefix + 1])) {
            case pqmn::Action::REGISTER: signatures = 3; break;
            case pqmn::Action::UPDATE: signatures = 2; break;
            case pqmn::Action::SERVICE:
            case pqmn::Action::REVOKE: signatures = 1; break;
            default: return SerializeHash(tx);
            }
        }
        const size_t omitted = signatures * mldsa44::SIGNATURE_SIZE;
        if (size <= omitted) return SerializeHash(tx);
        writer.write(reinterpret_cast<const char*>(bytes.data() + start), prefix + size - omitted);
    }
    return writer.GetHash();
}
}

uint256 CMutableTransaction::GetHash() const { return TransactionID(*this); }
uint256 CTransaction::ComputeHash() const { return TransactionID(*this); }
bool CTransaction::HasPQWitness() const { return WitnessTransaction(*this); }
uint256 CTransaction::GetWitnessHash() const { return HasPQWitness() ? SerializeHash(*this) : GetHash(); }

size_t CTransaction::DynamicMemoryUsage() const
{
    return memusage::RecursiveDynamicUsage(vin) + memusage::RecursiveDynamicUsage(vout) +
           (extraPayload ? memusage::DynamicUsage(*extraPayload) : 0);
}

/* For backward compatibility, the hash is initialized to 0. TODO: remove the need for this default constructor entirely. */
CTransaction::CTransaction() : vin(), vout(), nVersion(CTransaction::CURRENT_VERSION), nType(TxType::NORMAL), nLockTime(0), hash() {}
CTransaction::CTransaction(const CMutableTransaction &tx) : vin(tx.vin), vout(tx.vout), nVersion(tx.nVersion), nType(tx.nType), nLockTime(tx.nLockTime), sapData(tx.sapData), extraPayload(tx.extraPayload), hash(ComputeHash()) {}
CTransaction::CTransaction(CMutableTransaction &&tx) : vin(std::move(tx.vin)), vout(std::move(tx.vout)), nVersion(tx.nVersion), nType(tx.nType), nLockTime(tx.nLockTime), sapData(tx.sapData), extraPayload(tx.extraPayload), hash(ComputeHash()) {}

bool CTransaction::IsCoinStake() const
{
    if (vin.empty())
        return false;

    if (vin[0].prevout.IsNull())
        return false;

    return (vout.size() >= 2 && vout[0].IsEmpty());
}

bool CTransaction::HasExchangeAddr() const
{
    return std::any_of(vout.begin(), vout.end(), [](const auto& txout) { return txout.scriptPubKey.IsPayToExchangeAddress(); });
}

bool CTransaction::HasP2CSOutputs() const
{
    for(const CTxOut& txout : vout) {
        if (txout.scriptPubKey.IsPayToColdStaking())
            return true;
    }
    return false;
}

CAmount CTransaction::GetValueOut() const
{
    CAmount nValueOut = 0;
    for (const CTxOut& out : vout) {
        // OrganicLife: previously MoneyRange() was called here. This has been replaced with negative check and boundary wrap check.
        if (out.nValue < 0)
            throw std::runtime_error("CTransaction::GetValueOut() : value out of range : less than 0");

        if (nValueOut + out.nValue < nValueOut)
            throw std::runtime_error("CTransaction::GetValueOut() : value out of range : wraps the int64_t boundary");

        nValueOut += out.nValue;
    }

    // Sapling
    if (hasSaplingData() && sapData->valueBalance < 0) {
        // NB: negative valueBalance "takes" money from the transparent value pool just as outputs do
        nValueOut += -sapData->valueBalance;

        // Verify Sapling version
        if (!isSaplingVersion())
            throw std::runtime_error("GetValueOut(): invalid tx version");
    }

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    if (pqshielded::IsExperiment(*this)) {
        const CAmount balance = pqshielded::ValueBalance(*this);
        if (balance < 0) {
            if (nValueOut > INT64_MAX + balance) throw std::runtime_error("shielded value out overflow");
            nValueOut -= balance;
        }
    }
#endif
    return nValueOut;
}

CAmount CTransaction::GetShieldedValueIn() const
{
    CAmount nValue = 0;

    if (hasSaplingData() && sapData->valueBalance > 0) {
        // NB: positive valueBalance "gives" money to the transparent value pool just as inputs do
        nValue += sapData->valueBalance;

        // Verify Sapling
        if (!isSaplingVersion())
            throw std::runtime_error("GetValueOut(): invalid tx version");
    }

#ifdef ENABLE_PQ_SHIELDED_EXPERIMENT
    if (pqshielded::IsExperiment(*this)) return std::max(CAmount{0}, pqshielded::ValueBalance(*this));
#endif
    return nValue;
}

unsigned int CTransaction::GetTotalSize() const
{
    return ::GetSerializeSize(*this, PROTOCOL_VERSION);
}

std::string CTransaction::ToString() const
{
    std::ostringstream ss;
    ss << "CTransaction(hash=" << GetHash().ToString().substr(0, 10)
       << ", ver=" << nVersion
       << ", type=" << nType
       << ", vin.size=" << vin.size()
       << ", vout.size=" << vout.size()
       << ", nLockTime=" << nLockTime;
    if (IsShieldedTx()) {
        ss << ", valueBalance=" << sapData->valueBalance
           << ", vShieldedSpend.size=" << sapData->vShieldedSpend.size()
           << ", vShieldedOutput.size=" << sapData->vShieldedOutput.size();
    }
    if (IsSpecialTx()) {
        ss << ", extraPayload.size=" << extraPayload->size();
    }
    ss << ")\n";
    for (const auto& in : vin)
        ss << "    " << in.ToString() << "\n";
    for (const auto& out : vout)
        ss << "    " << out.ToString() << "\n";
    return ss.str();
}
