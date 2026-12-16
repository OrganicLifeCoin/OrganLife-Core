#ifndef OLC_CONSENSUS_LEGACY_COMMITMENT_H
#define OLC_CONSENSUS_LEGACY_COMMITMENT_H

#include "uint256.h"

// V5 headers still commit to the empty tree on PQ-only chains. This wire
// constant is checked against the reference implementation in merkletree_tests.
inline const uint256& EmptyLegacyCommitment()
{
    static const uint256 root = uint256S("3e49b5f954aa9d3545bc6c37744661eea48d7c34e3000d82b7f0010c30f4c2fb");
    return root;
}

#endif
