// Copyright (c) 2009-2015 The Bitcoin developers
// Copyright (c) 2014-2015 The Dash developers
// Copyright (c) 2015-2022 The PIVX Core developers
// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "rpc/server.h"

#include "clientversion.h"
#include "evo/pqmnauth.h"
#include "init.h"
#include "pqaddress.h"
#include "net.h"
#include "netbase.h"
#include "net_processing.h"
#include "optional.h"
#include "pqanchors.h"
#include "pqfinality.h"
#include "pqservice.h"
#include "protocol.h"
#include "sync.h"
#include "timedata.h"
#include "guiinterface.h"
#include "util/system.h"
#include "version.h"
#include "validation.h"
#include "warnings.h"

#include <algorithm>
#include <map>

#include <univalue.h>


UniValue getpqfinalityinfo(const JSONRPCRequest& request)
{
    if (request.fHelp || !request.params.empty())
        throw std::runtime_error("getpqfinalityinfo\n"
            "Report the local PQ finality runtime state. A merely configured bootstrap or node is never\n"
            "reported as operational: \"validated\" is false until the pinned checkpoint verifies against\n"
            "the active chain. The voting round is runtime progress, not proof of a signature.\n"
            "Result:\n"
            "  configured       (boolean) pinned bootstrap checkpoint present (test chains only)\n"
            "  validated        (boolean) checkpoint verified against the active chain\n"
            "  anchor_height    (numeric) highest locally finalized height\n"
            "  anchor_hash      (string)  block hash finalized at anchor_height\n"
            "  committee_size   (numeric) committee size at the anchor\n"
            "  voting_height    (numeric) next height the runtime votes on\n"
            "  voting_round     (numeric) current runtime round at voting_height\n"
            "  locked           (boolean) this identity holds a journaled lock at voting_height\n"
            "  locked_value     (string)  locked block hash, if locked\n"
            "  member           (boolean) the local operator is in the voting committee\n");
    if (!Params().SupportsPQ())
        throw JSONRPCError(RPC_MISC_ERROR, "PQ finality is not active on this network");
    bool configured, validated, hasLock, isMember;
    uint32_t anchorHeight, committeeSize, votingHeight, votingRound;
    uint256 anchorHash, lockedValue;
    pqfinality::Manager::Get().GetStatus(configured, validated, anchorHeight, anchorHash, committeeSize,
                                         votingHeight, votingRound, hasLock, lockedValue, isMember);
    UniValue result(UniValue::VOBJ);
    result.pushKV("configured", configured);
    result.pushKV("validated", validated);
    result.pushKV("anchor_height", uint64_t(anchorHeight));
    result.pushKV("anchor_hash", anchorHash.GetHex());
    result.pushKV("committee_size", uint64_t(committeeSize));
    result.pushKV("voting_height", uint64_t(votingHeight));
    result.pushKV("voting_round", uint64_t(votingRound));
    result.pushKV("locked", hasLock);
    result.pushKV("locked_value", lockedValue.GetHex());
    result.pushKV("member", isMember);
    return result;
}

UniValue initpqjournal(const JSONRPCRequest& request)
{
    if (request.fHelp || !request.params.empty())
        throw std::runtime_error("initpqjournal\n"
            "Initialize this configured walletless operator's finality journal for FIRST USE only.\n"
            "Initialize before finality voting, then restart. Testnet also needs its approved checkpoint. Existing or partial\n"
            "state is never overwritten. Do not use after losing signing history or restoring an old\n"
            "backup: rotate the operator key through the controller instead. Returns true.\n");
    LOCK(cs_main);
    const auto* local = GetPQOperator();
    if (!local || !evoDb || !pq::MasternodesActive(Params(), chainActive.Height()))
        throw JSONRPCError(RPC_MISC_ERROR, "Requires a configured walletless operator on an active test chain");
    if (pqanchor::GetBootstrap())
        throw JSONRPCError(RPC_MISC_ERROR, "Initialize before configuring -pqbootstrap");
    pqmn::Index index(*evoDb, Params());
    pqmn::Record record;
    if (!index.MatchesChainTip(chainActive.Tip()) || !index.Get(local->Registration(), record) ||
        record.revoked || record.operatorKey != local->PublicKey() ||
        !record.MatureAt(chainActive.Height(), Params().GetConsensus().MasternodeCollateralMinConf()))
        throw JSONRPCError(RPC_MISC_ERROR, "Requires a current mature operator registration");
    std::string reason;
    if (!pqjournal::Journal::Initialize(GetDataDir(), Params().GetConsensus().hashGenesisBlock,
                                      local->Registration(), local->PublicKey(), reason))
        throw JSONRPCError(RPC_MISC_ERROR, reason);
    return true;
}

UniValue getpqoperatorinfo(const JSONRPCRequest& request)
{
    if (request.fHelp || !request.params.empty())
        throw std::runtime_error("getpqoperatorinfo\nReturns the local operator credential identity and, when the\n"
                                 "finality runtime runs, its journaled voting state. Credential presence is pending status,\n"
                                 "never service readiness, authentication or finality authority. No secrets are returned.\n"
                                 "Result: configured (boolean), registration (hex), publickey (ML-DSA-44 hex),\n"
                                 "journal_available (boolean, when a bootstrap is configured), journal_finalized_height\n"
                                 "(numeric), journal_voted_height (highest retained vote, zero if none),\n"
                                 "journal_locked (boolean).");
    LOCK(cs_main);
    UniValue result(UniValue::VOBJ);
    const auto* pending = GetPQOperator();
    result.pushKV("configured", pending != nullptr);
    if (pending) {
        result.pushKV("registration", pending->Registration().GetHex());
        result.pushKV("publickey", HexStr(pending->PublicKey()));
    }
    if ((pqanchor::UsesAutomaticBootstrap(Params()) || pqanchor::GetBootstrap()) && pending) {
        // Narrowly typed journal introspection only; no key material.
        LOCK(cs_main);
        // Journal state is exposed through the finality status aggregate.
        bool configured, validated, hasLock, isMember;
        uint32_t anchorHeight, committeeSize, votingHeight, votingRound;
        uint256 anchorHash, lockedValue;
        pqfinality::Manager::Get().GetStatus(configured, validated, anchorHeight, anchorHash,
                                             committeeSize, votingHeight, votingRound, hasLock,
                                             lockedValue, isMember);
        uint32_t finalized, voted, round;
        const bool available = pqfinality::Manager::Get().GetJournalProgress(finalized, voted, round);
        result.pushKV("journal_available", available);
        result.pushKV("journal_finalized_height", uint64_t(finalized));
        result.pushKV("journal_voted_height", uint64_t(voted));
        result.pushKV("journal_voting_round", uint64_t(round));
        result.pushKV("journal_locked", hasLock);
    }
    return result;
}

UniValue listpqmasternodes(const JSONRPCRequest& request)
{
    if (request.fHelp || !request.params.empty())
        throw std::runtime_error("listpqmasternodes\nList the current confirmed PQ registry.\n"
            "Works without a wallet. Sequence is a decimal string. Registration does not imply service, rewards or finality.\n");
    LOCK(cs_main);
    if (!pq::MasternodesActive(Params(), chainActive.Height() + 1) || !evoDb)
        throw JSONRPCError(RPC_MISC_ERROR, "PQ masternodes are not active on this network");
    UniValue result(UniValue::VARR);
    try {
        pqmn::Index index(*evoDb, Params());
        if (!index.MatchesChainTip(chainActive.Tip())) throw std::runtime_error("stale registry");
        // Service evidence over the consensus window (deterministic, from
        // in-block certificates; absent certificates waive only service evidence).
        const int height = chainActive.Height();
        const uint32_t nextHeight = uint32_t(height) + 1;
        const uint32_t window = uint32_t(Params().GetConsensus().nPQServiceWindow);
        std::map<uint256, uint32_t> lastCert;
        bool anyCert = false;
        pqanchor::SignersInWindow(*evoDb, Params(), uint32_t(height), window, lastCert, anyCert);
        const auto records = index.List();
        const bool anyHeartbeat = std::any_of(records.begin(), records.end(), [&](const auto& entry) {
            return pqservice::Recent(entry.second, nextHeight, Params());
        });
        for (const auto& entry : records) {
            const auto& record = entry.second;
            UniValue item(UniValue::VOBJ);
            item.pushKV("registration", entry.first.GetHex());
            item.pushKV("collateral_txid", record.collateral.hash.GetHex());
            item.pushKV("collateral_vout", static_cast<uint64_t>(record.collateral.n));
            item.pushKV("owner_publickey", HexStr(record.owner));
            item.pushKV("operator_publickey", HexStr(record.operatorKey));
            item.pushKV("payout_address", pq::EncodeAddress(record.payout, Params().NetworkIDString()));
            item.pushKV("operator_reward", record.operatorReward);
            item.pushKV("operator_payout_address", record.operatorPayout == pq::KeyID{} ? "" :
                        pq::EncodeAddress(record.operatorPayout, Params().NetworkIDString()));
            item.pushKV("service", record.service == CService() ? "" : record.service.ToString());
            item.pushKV("sequence", std::to_string(record.sequence));
            item.pushKV("registered_height", static_cast<uint64_t>(record.registeredHeight));
            item.pushKV("collateral_height", static_cast<uint64_t>(record.collateralHeight));
            item.pushKV("last_paid_height", static_cast<uint64_t>(record.lastPaidHeight));
            item.pushKV("revived_height", static_cast<uint64_t>(record.revivedHeight));
            item.pushKV("last_heartbeat_height", static_cast<uint64_t>(record.lastHeartbeatHeight));
            item.pushKV("revoked", record.revoked);
            // A finality stall waives service evidence, not revocation,
            // collateral maturity or the requirement for a service endpoint.
            const bool inGrace = record.registeredHeight != 0 &&
                nextHeight >= record.registeredHeight &&
                nextHeight - record.registeredHeight <= window;
            const bool signedRecent = lastCert.count(entry.first) != 0;
            const bool configured = !record.revoked && record.service != CService() &&
                record.MatureAt(nextHeight, Params().GetConsensus().MasternodeCollateralMinConf());
            const bool eligible = pqservice::Active(Params(), nextHeight) ?
                pqservice::Eligible(record, nextHeight, Params(), anyHeartbeat) :
                (!pqanchor::GetBootstrap() || !anyCert || inGrace || signedRecent);
            item.pushKV("eligible", configured && eligible);
            const auto cert = lastCert.find(entry.first);
            item.pushKV("last_cert_height", cert == lastCert.end() ? NullUniValue :
                        UniValue(uint64_t(cert->second)));
            result.push_back(item);
        }
    } catch (const std::exception&) {
        throw JSONRPCError(RPC_DATABASE_ERROR, "PQ masternode registry is unavailable or not current");
    }
    return result;
}

UniValue getconnectioncount(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 0)
        throw std::runtime_error(
            "getconnectioncount\n"
            "\nReturns the number of connections to other nodes.\n"

            "\nbResult:\n"
            "n          (numeric) The connection count\n"

            "\nExamples:\n" +
            HelpExampleCli("getconnectioncount", "") + HelpExampleRpc("getconnectioncount", ""));

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    return (int)g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL);
}

UniValue ping(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 0)
        throw std::runtime_error(
            "ping\n"
            "\nRequests that a ping be sent to all other nodes, to measure ping time.\n"
            "Results provided in getpeerinfo, pingtime and pingwait fields are decimal seconds.\n"
            "Ping command is handled in queue with all other commands, so it measures processing backlog, not just network ping.\n"

            "\nExamples:\n" +
            HelpExampleCli("ping", "") + HelpExampleRpc("ping", ""));

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    // Request that each node send a ping during next message processing pass
    g_connman->ForEachNode([](CNode* pnode) {
        pnode->fPingQueued = true;
    });
    return NullUniValue;
}

UniValue getpeerinfo(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 0)
        throw std::runtime_error(
            "getpeerinfo\n"
            "\nReturns data about each connected network node as a json array of objects.\n"

            "\nbResult:\n"
            "[\n"
            "  {\n"
            "    \"id\": n,                   (numeric) Peer index\n"
            "    \"addr\":\"host:port\",      (string) The ip address and port of the peer\n"
            "    \"addrlocal\":\"ip:port\",   (string) local address\n"
            "    \"mapped_as\":\"mapped_as\", (string) The AS in the BGP route to the peer used for diversifying\n"
                                                       "peer selection (only available if the asmap config flag is set)\n"
            "    \"services\":\"xxxxxxxxxxxxxxxx\",   (string) The services offered\n"
            "    \"lastsend\": ttt,           (numeric) The time in seconds since epoch (Jan 1 1970 GMT) of the last send\n"
            "    \"lastrecv\": ttt,           (numeric) The time in seconds since epoch (Jan 1 1970 GMT) of the last receive\n"
            "    \"bytessent\": n,            (numeric) The total bytes sent\n"
            "    \"bytesrecv\": n,            (numeric) The total bytes received\n"
            "    \"conntime\": ttt,           (numeric) The connection time in seconds since epoch (Jan 1 1970 GMT)\n"
            "    \"timeoffset\": ttt,         (numeric) The time offset in seconds\n"
            "    \"pingtime\": n,             (numeric) ping time\n"
            "    \"pingwait\": n,             (numeric) ping wait\n"
            "    \"version\": v,              (numeric) The peer version, such as 7001\n"
            "    \"subver\": \"/Pivx Core:x.x.x.x/\",  (string) The string version\n"
            "    \"inbound\": true|false,     (boolean) Inbound (true) or Outbound (false)\n"
            "    \"addnode\": true|false,     (boolean) Whether connection was due to addnode and is using an addnode slot\n"
            "    \"masternode\": true|false,  (boolean) Whether the connection is only for masternode quorums related messages\n"
            "    \"startingheight\": n,       (numeric) The starting height (block) of the peer\n"
            "    \"banscore\": n,             (numeric) The ban score\n"
            "    \"synced_headers\": n,       (numeric) The last header we have in common with this peer\n"
            "    \"synced_blocks\": n,        (numeric) The last block we have in common with this peer\n"
            "    \"inflight\": [\n"
            "       n,                        (numeric) The heights of blocks we're currently asking from this peer\n"
            "       ...\n"
            "    ]\n"
            "    \"addr_processed\": n,       (numeric) The total number of addresses processed, excluding those dropped due to rate limiting\n"
            "    \"addr_rate_limited\": n,       (numeric) The total number of addresses dropped due to rate limiting\n"
            "    \"bytessent_per_msg\": {\n"
            "       \"addr\": n,             (numeric) The total bytes sent aggregated by message type\n"
            "       ...\n"
            "    }\n"
            "    \"bytesrecv_per_msg\": {\n"
            "       \"addr\": n,             (numeric) The total bytes received aggregated by message type\n"
            "       ...\n"
            "    }\n"
            "   \"masternode_iqr_conn\": true|false,          (boolean) Whether the connection is an intra-quorum relay connection or not\n"
            "   \"verif_mn_proreg_tx_hash\": \"hex\",         (string) The MN provider register tx hash (if the connection is verified)\n"
            "   \"verif_mn_operator_pubkey_hash\": \"hex\",   (string) The MN operator pubkey hash (if the connection is verified)\n"
            "  }\n"
            "  ,...\n"
            "]\n"

            "\nExamples:\n" +
            HelpExampleCli("getpeerinfo", "") + HelpExampleRpc("getpeerinfo", ""));

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    std::vector<CNodeStats> vstats;
    g_connman->GetNodeStats(vstats);

    UniValue ret(UniValue::VARR);

    for (const CNodeStats& stats : vstats) {
        UniValue obj(UniValue::VOBJ);
        CNodeStateStats statestats;
        bool fStateStats = GetNodeStateStats(stats.nodeid, statestats);
        obj.pushKV("id", stats.nodeid);
        obj.pushKV("addr", stats.addrName);
        if (!(stats.addrLocal.empty()))
            obj.pushKV("addrlocal", stats.addrLocal);
        if (stats.m_mapped_as != 0) {
            obj.pushKV("mapped_as", uint64_t(stats.m_mapped_as));
        }
        obj.pushKV("pq_encrypted", stats.pqEncrypted);
        obj.pushKV("services", strprintf("%016x", stats.nServices));
        obj.pushKV("lastsend", stats.nLastSend);
        obj.pushKV("lastrecv", stats.nLastRecv);
        obj.pushKV("bytessent", stats.nSendBytes);
        obj.pushKV("bytesrecv", stats.nRecvBytes);
        obj.pushKV("conntime", stats.nTimeConnected);
        obj.pushKV("timeoffset", stats.nTimeOffset);
        obj.pushKV("pingtime", stats.dPingTime);
        if (stats.dPingWait > 0.0)
            obj.pushKV("pingwait", stats.dPingWait);
        obj.pushKV("version", stats.nVersion);
        // Use the sanitized form of subver here, to avoid tricksy remote peers from
        // corrupting or modifying the JSON output by putting special characters in
        // their ver message.
        obj.pushKV("subver", stats.cleanSubVer);
        obj.pushKV("inbound", stats.fInbound);
        obj.pushKV("addnode", stats.fAddnode);
        obj.pushKV("masternode", stats.m_masternode_connection);
        obj.pushKV("startingheight", stats.nStartingHeight);
        if (fStateStats) {
            obj.pushKV("banscore", statestats.nMisbehavior);
            obj.pushKV("synced_headers", statestats.nSyncHeight);
            obj.pushKV("synced_blocks", statestats.nCommonHeight);
            UniValue heights(UniValue::VARR);
            for (int height : statestats.vHeightInFlight) {
                heights.push_back(height);
            }
            obj.pushKV("inflight", heights);
            obj.pushKV("addr_processed", statestats.m_addr_processed);
            obj.pushKV("addr_rate_limited", statestats.m_addr_rate_limited);
            obj.pushKV("pq_registration", statestats.pq_registration.IsNull() ? "" : statestats.pq_registration.GetHex());
        }
        obj.pushKV("whitelisted", stats.fWhitelisted);

        UniValue sendPerMsgCmd(UniValue::VOBJ);
        for (const mapMsgCmdSize::value_type &i : stats.mapSendBytesPerMsgCmd) {
            if (i.second > 0)
                sendPerMsgCmd.pushKV(i.first, i.second);
        }
        obj.pushKV("bytessent_per_msg", sendPerMsgCmd);

        UniValue recvPerMsgCmd(UniValue::VOBJ);
        for (const mapMsgCmdSize::value_type &i : stats.mapRecvBytesPerMsgCmd) {
            if (i.second > 0)
                recvPerMsgCmd.pushKV(i.first, i.second);
        }
        obj.pushKV("bytesrecv_per_msg", recvPerMsgCmd);

        // DMN data
        if (stats.m_masternode_connection) {
            obj.pushKV("masternode_iqr_conn", stats.m_masternode_iqr_connection);
            obj.pushKV("verif_mn_proreg_tx_hash", stats.verifiedProRegTxHash.GetHex());
            obj.pushKV("verif_mn_operator_pubkey_hash", stats.verifiedPubKeyHash.GetHex());
        }

        ret.push_back(obj);
    }

    return ret;
}

UniValue getforkguardstatus(const JSONRPCRequest& request)
{
    if (request.fHelp || !request.params.empty()) {
        throw std::runtime_error(
            "getforkguardstatus\n"
            "\nReturns divergence-recovery (ForkGuard) runtime status.\n"
            "\nResult:\n"
            "{\n"
            "  \"mode\": \"str\",                      (string) NORMAL|DIVERGED|RECOVERY|CAUTION\n"
            "  \"local_height\": n,                    (numeric) local tip height\n"
            "  \"peer_majority_height\": n,            (numeric) majority peer height sample\n"
            "  \"divergence_blocks\": n,               (numeric) absolute local/majority height delta\n"
            "  \"sampled_peers\": n,                   (numeric) peer count used for majority sample\n"
            "  \"sustained_samples\": n,               (numeric) current sustained divergence samples\n"
            "  \"required_sustained_samples\": n,      (numeric) samples required to enter recovery\n"
            "  \"staking_paused\": true|false,         (boolean) whether local staking is paused by ForkGuard\n"
            "  \"last_mode_change\": ttt,              (numeric) unix timestamp for last mode change\n"
            "  \"last_recovery_trigger\": ttt,         (numeric) unix timestamp for last recovery trigger\n"
            "  \"last_reason\": \"str\"                (string) reason attached to current/last mode transition\n"
            "}\n"
            "\nExamples:\n" +
            HelpExampleCli("getforkguardstatus", "") +
            HelpExampleRpc("getforkguardstatus", ""));
    }

    ForkGuardStatus status;
    if (!GetForkGuardStatus(status)) {
        throw JSONRPCError(RPC_INTERNAL_ERROR, "Unable to read ForkGuard status");
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("mode", status.mode);
    result.pushKV("local_height", status.local_height);
    result.pushKV("peer_majority_height", status.peer_majority_height);
    result.pushKV("divergence_blocks", status.divergence_blocks);
    result.pushKV("sampled_peers", status.sampled_peers);
    result.pushKV("sustained_samples", status.sustained_samples);
    result.pushKV("required_sustained_samples", status.required_sustained_samples);
    result.pushKV("staking_paused", status.staking_paused);
    result.pushKV("last_mode_change", status.last_mode_change);
    result.pushKV("last_recovery_trigger", status.last_recovery_trigger);
    result.pushKV("last_reason", status.last_reason);
    return result;
}

UniValue addnode(const JSONRPCRequest& request)
{
    std::string strCommand;
    if (request.params.size() == 2)
        strCommand = request.params[1].get_str();
    if (request.fHelp || request.params.size() != 2 ||
        (strCommand != "onetry" && strCommand != "add" && strCommand != "remove"))
        throw std::runtime_error(
            "addnode \"node\" \"add|remove|onetry\"\n"
            "\nAttempts add or remove a node from the addnode list.\n"
            "Or try a connection to a node once.\n"

            "\nArguments:\n"
            "1. \"node\"     (string, required) The node (see getpeerinfo for nodes)\n"
            "2. \"command\"  (string, required) 'add' to add a node to the list, 'remove' to remove a node from the list, 'onetry' to try a connection to the node once\n"

            "\nExamples:\n" +
            HelpExampleCli("addnode", "\"192.168.0.6:31616\" \"onetry\"") + HelpExampleRpc("addnode", "\"192.168.0.6:31616\", \"onetry\""));

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    std::string strNode = request.params[0].get_str();

    if (strCommand == "onetry") {
        CAddress addr;
        g_connman->OpenNetworkConnection(addr, false, nullptr, strNode.c_str());
        return NullUniValue;
    }

    if (strCommand == "add") {
        if(!g_connman->AddNode(strNode))
            throw JSONRPCError(RPC_CLIENT_NODE_ALREADY_ADDED, "Error: Node already added");
    } else if (strCommand == "remove") {
        if(!g_connman->RemoveAddedNode(strNode))
            throw JSONRPCError(RPC_CLIENT_NODE_NOT_ADDED, "Error: Node has not been added.");
    }

    return NullUniValue;
}

UniValue disconnectnode(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 1)
        throw std::runtime_error(
            "disconnectnode \"node\" \n"
            "\nImmediately disconnects from the specified node.\n"

            "\nArguments:\n"
            "1. \"node\"     (string, required) The node (see getpeerinfo for nodes)\n"

            "\nExamples:\n"
            + HelpExampleCli("disconnectnode", "\"192.168.0.6:8333\"")
            + HelpExampleRpc("disconnectnode", "\"192.168.0.6:8333\"")
        );

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    bool ret = g_connman->DisconnectNode(request.params[0].get_str());
    if (!ret)
        throw JSONRPCError(RPC_CLIENT_NODE_NOT_CONNECTED, "Node not found in connected nodes");

    return NullUniValue;
}

UniValue getaddednodeinfo(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() < 1 || request.params.size() > 2)
        throw std::runtime_error(
            "getaddednodeinfo dummy ( \"node\" )\n"
            "\nReturns information about the given added node, or all added nodes\n"
            "(note that onetry addnodes are not listed here)\n"

            "\nArguments:\n"
            "1. dummy      (boolean, required) Kept for historical purposes but ignored\n"
            "2. \"node\"   (string, optional) If provided, return information about this specific node, otherwise all nodes are returned.\n"

            "\nResult:\n"
            "[\n"
            "  {\n"
            "    \"addednode\" : \"192.168.0.201\",   (string) The node ip address or name (as provided to addnode)\n"
            "    \"connected\" : true|false,          (boolean) If connected\n"
            "    \"addresses\" : [                    (list of objects) Only when connected = true\n"
            "       {\n"
            "         \"address\" : \"192.168.0.201:31616\",  (string) The pivx server IP and port we're connected to\n"
            "         \"connected\" : \"outbound\"           (string) connection, inbound or outbound\n"
            "       }\n"
            "     ]\n"
            "  }\n"
            "  ,...\n"
            "]\n"

            "\nExamples:\n" +
            HelpExampleCli("getaddednodeinfo", "true") + HelpExampleCli("getaddednodeinfo", "true \"192.168.0.201\"") + HelpExampleRpc("getaddednodeinfo", "true, \"192.168.0.201\""));

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    std::vector<AddedNodeInfo> vInfo = g_connman->GetAddedNodeInfo();

    if (request.params.size() == 2) {
        bool found = false;
        for (const AddedNodeInfo& info : vInfo) {
            if (info.strAddedNode == request.params[1].get_str()) {
                vInfo.assign(1, info);
                found = true;
                break;
            }
        }
        if (!found) {
            throw JSONRPCError(RPC_CLIENT_NODE_NOT_ADDED, "Error: Node has not been added.");
        }
    }

    UniValue ret(UniValue::VARR);

    for (const AddedNodeInfo& info : vInfo) {
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("addednode", info.strAddedNode);
        obj.pushKV("connected", info.fConnected);
        UniValue addresses(UniValue::VARR);
        if (info.fConnected) {
            UniValue address(UniValue::VOBJ);
            address.pushKV("address", info.resolvedAddress.ToString());
            address.pushKV("connected", info.fInbound ? "inbound" : "outbound");
            addresses.push_back(address);
        }
        obj.pushKV("addresses", addresses);
        ret.push_back(obj);
    }

    return ret;
}

UniValue getnettotals(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() > 0)
        throw std::runtime_error(
            "getnettotals\n"
            "\nReturns information about network traffic, including bytes in, bytes out,\n"
            "and current time.\n"

            "\nResult:\n"
            "{\n"
            "  \"totalbytesrecv\": n,   (numeric) Total bytes received\n"
            "  \"totalbytessent\": n,   (numeric) Total bytes sent\n"
            "  \"timemillis\": t        (numeric) Total cpu time\n"
            "}\n"

            "\nExamples:\n" +
            HelpExampleCli("getnettotals", "") + HelpExampleRpc("getnettotals", ""));

    if(!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    UniValue obj(UniValue::VOBJ);
    obj.pushKV("totalbytesrecv", g_connman->GetTotalBytesRecv());
    obj.pushKV("totalbytessent", g_connman->GetTotalBytesSent());
    obj.pushKV("timemillis", GetTimeMillis());
    return obj;
}

static UniValue GetNetworksInfo()
{
    UniValue networks(UniValue::VARR);
    for (int n = 0; n < NET_MAX; ++n) {
        enum Network network = static_cast<enum Network>(n);
        if (network == NET_UNROUTABLE || network == NET_I2P || network == NET_CJDNS || network == NET_INTERNAL) continue;
        proxyType proxy;
        UniValue obj(UniValue::VOBJ);
        GetProxy(network, proxy);
        obj.pushKV("name", GetNetworkName(network));
        obj.pushKV("limited", !IsReachable(network));
        obj.pushKV("reachable", IsReachable(network));
        obj.pushKV("proxy", proxy.IsValid() ? proxy.proxy.ToStringIPPort() : std::string());
        obj.pushKV("proxy_randomize_credentials", proxy.randomize_credentials);
        networks.push_back(obj);
    }
    return networks;
}

UniValue getnetworkinfo(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 0)
        throw std::runtime_error(
            "getnetworkinfo\n"
            "\nReturns an object containing various state info regarding P2P networking.\n"

            "\nResult:\n"
            "{\n"
            "  \"version\": xxxxx,                      (numeric) the server version\n"
            "  \"subversion\": \"/Pivx Core:x.x.x.x/\",     (string) the server subversion string\n"
            "  \"protocolversion\": xxxxx,              (numeric) the protocol version\n"
            "  \"localservices\": \"xxxxxxxxxxxxxxxx\", (string) the services we offer to the network\n"
            "  \"timeoffset\": xxxxx,                   (numeric) the time offset\n"
            "  \"connections\": xxxxx,                  (numeric) the number of connections\n"
            "  \"networkactive\": true|false,           (boolean) the network activity status\n"
            "  \"networks\": [                          (array) information per network\n"
            "  {\n"
            "    \"name\": \"xxx\",                     (string) network (ipv4, ipv6 or onion)\n"
            "    \"limited\": true|false,               (boolean) is the network limited using -onlynet?\n"
            "    \"reachable\": true|false,             (boolean) is the network reachable?\n"
            "    \"proxy\": \"host:port\"               (string) the proxy that is used for this network, or empty if none\n"
            "  }\n"
            "  ,...\n"
            "  ],\n"
            "  \"relayfee\": x.xxxxxxxx,                (numeric) minimum relay fee for transactions in " + CURRENCY_UNIT + "/kB\n"
            "  \"incrementalfee\": x.xxxxxxxx,          (numeric) minimum fee increment for mempool limiting or BIP 125 replacement in " + CURRENCY_UNIT + "/kB\n"
            "  \"localaddresses\": [                    (array) list of local addresses\n"
            "  {\n"
            "    \"address\": \"xxxx\",                 (string) network address\n"
            "    \"port\": xxx,                         (numeric) network port\n"
            "    \"score\": xxx                         (numeric) relative score\n"
            "  }\n"
            "  ,...\n"
            "  ]\n"
            "  \"warnings\": \"...\"                    (string) any network and blockchain warnings\n"
            "}\n"

            "\nExamples:\n" +
            HelpExampleCli("getnetworkinfo", "") + HelpExampleRpc("getnetworkinfo", ""));

    LOCK(cs_main);
    UniValue obj(UniValue::VOBJ);
    obj.pushKV("version", CLIENT_DISPLAY_VERSION);
    obj.pushKV("subversion",    strSubVersion);
    obj.pushKV("protocolversion", PROTOCOL_VERSION);
    if (g_connman)
        obj.pushKV("localservices", strprintf("%016x", g_connman->GetLocalServices()));
    obj.pushKV("timeoffset", GetTimeOffset());
    if (g_connman) {
        obj.pushKV("networkactive", g_connman->GetNetworkActive());
        obj.pushKV("connections",   (int)g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL));
    }
    obj.pushKV("networks", GetNetworksInfo());
    obj.pushKV("relayfee", ValueFromAmount(::minRelayTxFee.GetFeePerK()));
    UniValue localAddresses(UniValue::VARR);
    {
        LOCK(cs_mapLocalHost);
        for (const std::pair<const CNetAddr, LocalServiceInfo> &item : mapLocalHost) {
            UniValue rec(UniValue::VOBJ);
            rec.pushKV("address", item.first.ToString());
            rec.pushKV("port", item.second.nPort);
            rec.pushKV("score", item.second.nScore);
            localAddresses.push_back(rec);
        }
    }
    obj.pushKV("localaddresses", localAddresses);
    obj.pushKV("warnings", GetWarnings("statusbar"));
    return obj;
}

UniValue setban(const JSONRPCRequest& request)
{
    std::string strCommand;
    if (request.params.size() >= 2)
        strCommand = request.params[1].get_str();
    if (request.fHelp || request.params.size() < 2 ||
        (strCommand != "add" && strCommand != "remove"))
        throw std::runtime_error(
            "setban \"subnet\" \"add|remove\" ( bantime absolute )\n"
            "\nAttempts add or remove a IP/Subnet from the banned list.\n"

            "\nArguments:\n"
            "1. \"subnet\"       (string, required) The IP/Subnet (see getpeerinfo for nodes ip) with a optional netmask (default is /32 = single ip)\n"
            "2. \"command\"      (string, required) 'add' to add a IP/Subnet to the list, 'remove' to remove a IP/Subnet from the list\n"
            "3. \"bantime\"      (numeric, optional) time in seconds how long (or until when if [absolute] is set) the ip is banned (0 or empty means using the default time of 24h which can also be overwritten by the -bantime startup argument)\n"
            "4. \"absolute\"     (boolean, optional) If set, the bantime must be a absolute timestamp in seconds since epoch (Jan 1 1970 GMT)\n"

            "\nExamples:\n"
            + HelpExampleCli("setban", "\"192.168.0.6\" \"add\" 86400")
            + HelpExampleCli("setban", "\"192.168.0.0/24\" \"add\"")
            + HelpExampleRpc("setban", "\"192.168.0.6\", \"add\" 86400"));

    if (!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    CSubNet subNet;
    CNetAddr netAddr;
    bool isSubnet = false;

    if (request.params[0].get_str().find('/') != std::string::npos)
        isSubnet = true;

    if (!isSubnet) {
        CNetAddr resolved;
        LookupHost(request.params[0].get_str(), resolved, false);
        netAddr = resolved;
    } else
        LookupSubNet(request.params[0].get_str(), subNet);

    if (! (isSubnet ? subNet.IsValid() : netAddr.IsValid()) )
        throw JSONRPCError(RPC_CLIENT_NODE_ALREADY_ADDED, "Error: Invalid IP/Subnet");

    if (strCommand == "add")
    {
        if (isSubnet ? g_connman->IsBanned(subNet) : g_connman->IsBanned(netAddr))
            throw JSONRPCError(RPC_CLIENT_NODE_ALREADY_ADDED, "Error: IP/Subnet already banned");

        int64_t banTime = 0; //use standard bantime if not specified
        if (request.params.size() >= 3 && !request.params[2].isNull())
            banTime = request.params[2].get_int64();

        bool absolute = false;
        if (request.params.size() == 4)
            absolute = request.params[3].get_bool();

        isSubnet ? g_connman->Ban(subNet, BanReasonManuallyAdded, banTime, absolute) : g_connman->Ban(netAddr, BanReasonManuallyAdded, banTime, absolute);
    }
    else if(strCommand == "remove")
    {
        if (!( isSubnet ? g_connman->Unban(subNet) : g_connman->Unban(netAddr) ))
            throw JSONRPCError(RPC_MISC_ERROR, "Error: Unban failed");
    }
    return NullUniValue;
}

UniValue listbanned(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 0)
        throw std::runtime_error(
            "listbanned\n"
            "\nList all banned IPs/Subnets.\n"

            "\nResult:\n"
            "[\n"
            "  {\n"
            "    \"address\": \"xxx\",          (string) Network address of banned client.\n"
            "    \"banned_until\": nnn,         (numeric) Timestamp when the ban is lifted.\n"
            "    \"ban_created\": nnn,          (numeric) Timestamp when the ban was created.\n"
            "    \"ban_reason\": \"xxx\"        (string) Reason for banning.\n"
            "  }\n"
            "  ,...\n"
            "]\n"

            "\nExamples:\n"
            + HelpExampleCli("listbanned", "")
            + HelpExampleRpc("listbanned", ""));

    if (!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    banmap_t banMap;
    g_connman->GetBanned(banMap);

    UniValue bannedAddresses(UniValue::VARR);
    for (const auto& entry : banMap)
    {
        const CBanEntry& banEntry = entry.second;
        UniValue rec(UniValue::VOBJ);
        rec.pushKV("address", entry.first.ToString());
        rec.pushKV("banned_until", banEntry.nBanUntil);
        rec.pushKV("ban_created", banEntry.nCreateTime);
        rec.pushKV("ban_reason", banEntry.banReasonToString());

        bannedAddresses.push_back(rec);
    }

    return bannedAddresses;
}

UniValue clearbanned(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 0)
        throw std::runtime_error(
            "clearbanned\n"
            "\nClear all banned IPs.\n"

            "\nExamples:\n"
            + HelpExampleCli("clearbanned", "")
            + HelpExampleRpc("clearbanned", ""));

    if (!g_connman)
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");

    g_connman->ClearBanned();

    return NullUniValue;
}

static UniValue getnodeaddresses(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() > 2) {
        throw std::runtime_error(
            "getnodeaddresses ( count \"network\" )\n"
            "\nReturn known addresses which can potentially be used to find new nodes in the network\n"

            "\nArguments:\n"
            "1. count        (numeric, optional) The maximum number of addresses to return. Specify 0 to return all known addresses.\n"
            "2. \"network\"  (string, optional) Return only addresses of the specified network. Can be one of: ipv4, ipv6, onion."

            "\nResult:\n"
            "[\n"
            "  {\n"
            "    \"time\": ttt,                (numeric) Timestamp in seconds since epoch (Jan 1 1970 GMT) when the node was last seen\n"
            "    \"services\": n,              (numeric) The services offered by the node\n"
            "    \"address\": \"host\",        (string) The address of the node\n"
            "    \"port\": n,                  (numeric) The port number of the node\n"
            "    \"network\": \"xxxx\"         (string) The network (ipv4, ipv6, onion) the node connected through\n"
            "  }\n"
            "  ,...\n"
            "]\n"

            "\nExamples:\n"
            + HelpExampleCli("getnodeaddresses", "8")
            + HelpExampleCli("getnodeaddresses", "4 \"ipv4\"")
            + HelpExampleRpc("getnodeaddresses", "8")
            + HelpExampleRpc("getnodeaddresses", "4 \"ipv4\"")
        );
    }
    if (!g_connman) {
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");
    }

    const int count{request.params[0].isNull() ? 1 : request.params[0].get_int()};
    if (count < 0) throw JSONRPCError(RPC_INVALID_PARAMETER, "Address count out of range");

    const Optional<Network> network{request.params[1].isNull() ? nullopt : Optional<Network>{ParseNetwork(request.params[1].get_str())}};
    if (network == NET_UNROUTABLE) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Network not recognized: %s", request.params[1].get_str()));
    }

    // returns a shuffled list of CAddress
    const std::vector<CAddress> vAddr{g_connman->GetAddresses(count, /* max_pct */ 0, network)};
    UniValue ret(UniValue::VARR);

    for (const CAddress& addr : vAddr) {
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("time", (int)addr.nTime);
        obj.pushKV("services", (uint64_t)addr.nServices);
        obj.pushKV("address", addr.ToStringIP());
        obj.pushKV("port", addr.GetPort());
        obj.pushKV("network", GetNetworkName(addr.GetNetClass()));
        ret.push_back(obj);
    }
    return ret;
}

static UniValue addpeeraddress(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 2) {
        throw std::runtime_error(
            "addpeeraddress \"address\" port\n"
            "\nAdd the address of a potential peer to the address manager. This RPC is for testing only.\n"

            "\nArguments\n"
            "1. \"address\"     (string, required) The IP address of the peer\n"
            "2. port            (numeric, required) The port of the peer\n"

            "\nResult:\n"
            "{\n"
            "  \"success\": true|false      (boolean) Whether the peer address was successfully added to the address manager\n"
            "}\n"

            "\nExamples:\n"
            + HelpExampleCli("addpeeraddress", "\"1.2.3.4\" 31616")
            + HelpExampleRpc("addpeeraddress", "\"1.2.3.4\", 31616"));
    }
    if (!g_connman) {
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");
    }

    UniValue obj(UniValue::VOBJ);

    std::string addr_string = request.params[0].get_str();
    uint16_t port = request.params[1].get_int();

    CNetAddr net_addr;
    if (!LookupHost(addr_string, net_addr, false)) {
        obj.pushKV("success", false);
        return obj;
    }
    CAddress address = CAddress({net_addr, port}, ServiceFlags(NODE_NETWORK));
    address.nTime = GetAdjustedTime();
    // The source address is set equal to the address. This is equivalent to the peer
    // announcing itself.
    if (!g_connman->AddNewAddresses({address}, address)) {
        obj.pushKV("success", false);
        return obj;
    }

    obj.pushKV("success", true);
    return obj;
}

UniValue setnetworkactive(const JSONRPCRequest& request)
{
    if (request.fHelp || request.params.size() != 1) {
        throw std::runtime_error(
                "setnetworkactive \"true|false\"\n"
                "Disable/enable all p2p network activity.\n"

                "\nResult:\n"
                "status    (boolean) The final network activity status\n"
                "\nExamples:\n" +
                HelpExampleCli("setnetworkactive", "true") + HelpExampleRpc("setnetworkactive", "true"));
    }
    if (!g_connman) {
        throw JSONRPCError(RPC_CLIENT_P2P_DISABLED, "Error: Peer-to-peer functionality missing or disabled");
    }
    g_connman->SetNetworkActive(request.params[0].get_bool());
    return g_connman->GetNetworkActive();
}

// clang-format off
static const CRPCCommand commands[] =
{ //  category              name                      actor (function)         okSafe argNames
  //  --------------------- ------------------------  -----------------------  ------ --------
    { "network",            "addnode",                &addnode,                true,  {"node","command"} },
    { "network",            "clearbanned",            &clearbanned,            true,  {} },
    { "network",            "disconnectnode",         &disconnectnode,         true,  {"node"} },
    { "network",            "getaddednodeinfo",       &getaddednodeinfo,       true,  {"dummy","node"} },
    { "network",            "getconnectioncount",     &getconnectioncount,     true,  {} },
    { "network",            "getnettotals",           &getnettotals,           true,  {} },
    { "network",            "getnetworkinfo",         &getnetworkinfo,         true,  {} },
    { "network",            "getpqoperatorinfo",       &getpqoperatorinfo,       true,  {} },
    { "network",            "initpqjournal",           &initpqjournal,           true,  {} },
    { "network",            "getpqfinalityinfo",       &getpqfinalityinfo,       true,  {} },
    { "network",            "listpqmasternodes",       &listpqmasternodes,       true,  {} },
    { "network",            "getnodeaddresses",       &getnodeaddresses,       true,  {"count"} },
    { "network",            "getpeerinfo",            &getpeerinfo,            true,  {} },
    { "network",            "getforkguardstatus",     &getforkguardstatus,     true,  {} },
    { "network",            "listbanned",             &listbanned,             true,  {} },
    { "network",            "ping",                   &ping,                   true,  {} },
    { "network",            "setban",                 &setban,                 true,  {"subnet", "command", "bantime", "absolute"} },
    { "network",            "setnetworkactive",       &setnetworkactive,       true,  {"active"} },

    /** Not shown in help */
    { "hidden",             "addpeeraddress",         &addpeeraddress,         true,  {"address", "port"} },
};
// clang-format on

void RegisterNetRPCCommands(CRPCTable &tableRPC)
{
    for (unsigned int vcidx = 0; vcidx < ARRAYLEN(commands); vcidx++) {
        if (std::string(commands[vcidx].name) != "getforkguardstatus")
            tableRPC.appendCommand(commands[vcidx].name, &commands[vcidx]);
    }
}
