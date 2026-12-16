#ifndef PIVX_CHAINPARAMSSEEDS_H
#define PIVX_CHAINPARAMSSEEDS_H
/**
 * List of fixed seed nodes for the OrganicLife network
 * Fallback endpoints mirror the initial peers until independent DNS seeds are available.
 *
 * Each line contains a BIP155 serialized (networkID, addr, port) tuple.
 */
static const uint8_t chainparams_seed_main[] = {
    1, 4, 2, 29, 11, 56, 170, 201,
    1, 4, 2, 29, 14, 202, 170, 201,
};

static const uint8_t chainparams_seed_test[] = {
    1, 4, 2, 29, 11, 56, 194, 52,
    1, 4, 2, 29, 14, 202, 194, 52,
};

#endif // PIVX_CHAINPARAMSSEEDS_H
