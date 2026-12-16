// Copyright (c) 2018-2021 The Dash Core developers
// Copyright (c) 2021 The PIVX Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "evodb.h"
#include "clientversion.h"
#include "netaddress.h"

std::unique_ptr<CEvoDB> evoDb;

CEvoDBScopedCommitter::CEvoDBScopedCommitter(CEvoDB &_evoDB) :
    evoDB(_evoDB)
{
}

CEvoDBScopedCommitter::~CEvoDBScopedCommitter()
{
    if (!didCommitOrRollback)
        Rollback();
}

void CEvoDBScopedCommitter::Commit()
{
    assert(!didCommitOrRollback);
    didCommitOrRollback = true;
    evoDB.CommitCurTransaction();
}

void CEvoDBScopedCommitter::Rollback()
{
    assert(!didCommitOrRollback);
    didCommitOrRollback = true;
    evoDB.RollbackCurTransaction();
}

CEvoDB::CEvoDB(size_t nCacheSize, bool fMemory, bool fWipe) : db(fMemory ? "" : (GetDataDir() / "evodb"), nCacheSize, fMemory, fWipe, CLIENT_VERSION | ADDRV2_FORMAT),
                                                              rootBatch(CLIENT_VERSION | ADDRV2_FORMAT),
                                                              rootDBTransaction(db, rootBatch, CLIENT_VERSION | ADDRV2_FORMAT),
                                                              curDBTransaction(rootDBTransaction, rootDBTransaction, CLIENT_VERSION | ADDRV2_FORMAT)
{
}

void CEvoDB::CommitCurTransaction()
{
    LOCK(cs);
    curDBTransaction.Commit();
}

void CEvoDB::RollbackCurTransaction()
{
    LOCK(cs);
    curDBTransaction.Clear();
}

namespace {
const std::string PENDING_FLUSH = "pq_flush_v1";

// A root transaction has at most one final operation per key. Preserve its
// already serialized bytes, including network-specific address formats.
struct FlushRecord final : leveldb::WriteBatch::Handler {
    uint256 oldTip, newTip;
    std::vector<std::string> erased;
    std::vector<std::pair<std::string, std::string>> written;
    void Delete(const leveldb::Slice& key) override { erased.push_back(key.ToString()); }
    void Put(const leveldb::Slice& key, const leveldb::Slice& value) override {
        written.emplace_back(key.ToString(), value.ToString());
    }
    SERIALIZE_METHODS(FlushRecord, obj) {
        READWRITE(obj.oldTip, obj.newTip, obj.erased, obj.written);
    }
};
}

bool CEvoDB::PrepareFlush(const uint256& oldTip, const uint256& newTip)
{
    LOCK(cs);
    if (!curDBTransaction.IsClean() || db.Exists(PENDING_FLUSH) || newTip.IsNull()) return false;
    if (rootDBTransaction.IsClean()) return true;
    FlushRecord pending;
    pending.oldTip = oldTip;
    pending.newTip = newTip;
    rootDBTransaction.Commit();
    if (!rootBatch.batch.Iterate(&pending).ok()) return false;
    return db.Write(PENDING_FLUSH, pending, true);
}

bool CEvoDB::RecoverFlush(const uint256& coinsTip)
{
    LOCK(cs);
    if (!db.Exists(PENDING_FLUSH)) return true;
    if (!curDBTransaction.IsClean() || !rootDBTransaction.IsClean() || rootBatch.SizeEstimate()) return false;
    FlushRecord pending;
    if (!db.Read(PENDING_FLUSH, pending) || pending.newTip.IsNull()) return false;
    CDBBatch recovery(db.GetSerializationVersion());
    if (coinsTip == pending.newTip) {
        for (const auto& key : pending.erased) recovery.batch.Delete(key);
        for (const auto& entry : pending.written) recovery.batch.Put(entry.first, entry.second);
    } else if (coinsTip != pending.oldTip) {
        return false;
    }
    // Atomic removal with publication makes recovery itself restartable.
    recovery.Erase(PENDING_FLUSH);
    return db.WriteBatch(recovery, true);
}

bool CEvoDB::CommitRootTransaction()
{
    LOCK(cs);
    assert(curDBTransaction.IsClean());
    rootDBTransaction.Commit();
    rootBatch.Erase(PENDING_FLUSH);
    bool ret = db.WriteBatch(rootBatch, true);
    rootBatch.Clear();
    return ret;
}

bool CEvoDB::VerifyBestBlock(const uint256& hash)
{
    uint256 hashBestBlock;
    return Read(EVODB_BEST_BLOCK, hashBestBlock) && hashBestBlock == hash;
}

void CEvoDB::WriteBestBlock(const uint256& hash)
{
    Write(EVODB_BEST_BLOCK, hash);
}
