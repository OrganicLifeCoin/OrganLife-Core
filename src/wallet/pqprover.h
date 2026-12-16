// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_PQPROVER_H
#define ORGANICLIFE_PQPROVER_H
#if defined(ENABLE_WALLET) && defined(ENABLE_PQ_SHIELDED_EXPERIMENT)
#include <wallet/pqshieldedkey.h>
#include <atomic>
namespace pqshwallet {
int WorkerMain();
pqshielded::Payload RunWorker(const Secret& request, const std::atomic<bool>& cancelled);
}
#endif
#endif
