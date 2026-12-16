// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2013 The Bitcoin developers
// Copyright (c) 2016-2021 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef PIVX_UNDO_H
#define PIVX_UNDO_H

#include "chain.h"
#include "compressor.h"
#include "consensus/consensus.h"
#include "primitives/transaction.h"
#include "serialize.h"
#include "version.h"

/** Formatter for undo information for a CTxIn
 *
 *  Contains the prevout's CTxOut being spent, and its metadata as well
 *  (coinbase/coinstake or not, height). The serialization contains a
 *  dummy value of zero. This is be compatible with older versions which
 *  expect to see the transaction version there.
 */
struct TxInUndoFormatter
{
    template<typename Stream>
    void Ser(Stream &s, const Coin& txout) {
        ::Serialize(s, VARINT(txout.nHeight * 4 + (txout.fCoinBase ? 2u : 0u) + (txout.fCoinStake ? 1u : 0u)));
        if (txout.nHeight > 0) {
            // Required to maintain compatibility with older undo format.
            ::Serialize(s, (unsigned char)0);
        }
        ::Serialize(s, Using<TxOutCompression>(txout.out));
    }

    template<typename Stream>
    void Unser(Stream &s, Coin& txout) {
        unsigned int nCode = 0;
        ::Unserialize(s, VARINT(nCode));
        txout.nHeight = nCode >> 2;
        txout.fCoinBase = nCode & 2;
        txout.fCoinStake = nCode & 1;
        if (txout.nHeight > 0) {
            // Old versions stored the version number for the last spend of
            // a transaction's outputs. Non-final spends were indicated with
            // height = 0.
            unsigned int nVersionDummy;
            ::Unserialize(s, VARINT(nVersionDummy));
        }
        ::Unserialize(s, Using<TxOutCompression>(txout.out));
    }
};

/** Undo information for a CTransaction */
class CTxUndo
{
public:
    // undo information for all txins
    std::vector<Coin> vprevout;

    SERIALIZE_METHODS(CTxUndo, obj) { READWRITE(Using<VectorFormatter<TxInUndoFormatter>>(obj.vprevout)); }
};

/** Undo information for a CBlock */
class CBlockUndo
{
public:
    std::vector<CTxUndo> vtxundo; // for all but the coinbase

    // An impossible legacy transaction count marks a shielded extension.
    // Blocks without shielded changes keep byte-for-byte legacy undo.
    static constexpr uint64_t EXTENDED = MAX_SIZE + 1;
    std::vector<unsigned char> shielded;
    template<typename Stream> void Serialize(Stream& s) const {
        if (!shielded.empty()) {
            if (shielded.size() > 65536) throw std::ios_base::failure("oversize shielded undo");
            WriteCompactSize(s, EXTENDED);
            s << shielded;
        }
        s << vtxundo;
    }
    template<typename Stream> void Unserialize(Stream& s) {
        auto count = ReadCompactSize(s, false);
        shielded.clear();
        if (count == EXTENDED) {
            const auto length = ReadCompactSize(s);
            if (!length || length > 65536) throw std::ios_base::failure("invalid shielded undo length");
            shielded.resize(length);
            s.read(reinterpret_cast<char*>(shielded.data()), length);
            count = ReadCompactSize(s);
        }
        if (count > MAX_BLOCK_SIZE_CURRENT) throw std::ios_base::failure("invalid undo count");
        vtxundo.clear();
        for (uint64_t i = 0; i < count; ++i) {
            vtxundo.emplace_back();
            s >> vtxundo.back();
        }
    }
};

#endif // PIVX_UNDO_H
