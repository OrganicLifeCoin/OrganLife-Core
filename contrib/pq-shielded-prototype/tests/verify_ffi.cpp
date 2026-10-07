// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "olc_pqsh_experiment.h"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

static std::vector<uint8_t> Read(const char* path, size_t maximum)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size <= 0 || static_cast<uint64_t>(size) > maximum)
        throw std::runtime_error("missing, empty or oversized fixture");
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size) || file.peek() != EOF)
        throw std::runtime_error("failed exact fixture read");
    return bytes;
}

static void Check(bool value)
{
    if (!value) throw std::runtime_error("native verifier boundary check failed");
}

int main(int argc, char** argv)
{
    if (argc != 3) {
        std::cerr << "usage: verify-ffi <public-statement> <payment-proof>\n";
        return 2;
    }
    try {
        auto statement = Read(argv[1], OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES);
        const auto proof = Read(argv[2], OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES);
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), proof.data(), proof.size()) == 1);
        statement.back() ^= 1;
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), proof.data(), proof.size()) == 0);
        statement.back() ^= 1;
        statement[8] ^= 1;
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), proof.data(), proof.size()) == 0);
        statement[8] ^= 1;
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), proof.data(), proof.size() - 8) == 0);
        Check(olc_pqsh_verify_experiment(nullptr, statement.size(), proof.data(), proof.size()) == 0);
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), nullptr, proof.size()) == 0);
        Check(olc_pqsh_verify_experiment(statement.data(), 0, proof.data(), proof.size()) == 0);
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), proof.data(), 0) == 0);
        Check(olc_pqsh_verify_experiment(statement.data(), OLC_PQSH_EXPERIMENT_MAX_STATEMENT_BYTES + 1,
                                       proof.data(), proof.size()) == 0);
        Check(olc_pqsh_verify_experiment(statement.data(), statement.size(), proof.data(),
                                       OLC_PQSH_EXPERIMENT_MAX_PROOF_BYTES + 1) == 0);
        std::cout << "C++ / Rust experimental verifier boundary checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
