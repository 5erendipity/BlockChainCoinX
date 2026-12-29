// Copyright (c) 2012-2013 The PPCoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef PPCOIN_KERNEL_H
#define PPCOIN_KERNEL_H

#include "main.h"

// MODIFIER_INTERVAL: time to elapse before new modifier is computed
extern unsigned int nModifierInterval;

// MODIFIER_INTERVAL_RATIO:
// ratio of group interval length between the last group and the first group
static const int MODIFIER_INTERVAL_RATIO = 3;

// Compute the hash modifier for proof-of-stake
bool ComputeNextStakeModifier(const CBlockIndex* pindexPrev, uint64_t& nStakeModifier, bool& fGeneratedStakeModifier);

// Check whether stake kernel meets hash target
// Sets hashProofOfStake on success return
bool CheckStakeKernelHash(unsigned int nBits, const CBlock& blockFrom, unsigned int nTxPrevOffset, const CTransaction& txPrev, const COutPoint& prevout, unsigned int nTimeTx, uint256& hashProofOfStake, uint256& targetProofOfStake, bool fPrintProofOfStake=false);

// Check kernel hash target and coinstake signature
// Sets hashProofOfStake on success return
bool CheckProofOfStake(const CTransaction& tx, unsigned int nBits, uint256& hashProofOfStake, uint256& targetProofOfStake);

// Check whether the coinstake timestamp meets protocol
bool CheckCoinStakeTimestamp(int64_t nTimeBlock, int64_t nTimeTx);

// Get stake modifier checksum
unsigned int GetStakeModifierChecksum(const CBlockIndex* pindex);

// Check stake modifier hard checkpoints
bool CheckStakeModifierCheckpoints(int nHeight, unsigned int nStakeModifierChecksum);

// Get time weight using supplied timestamps
int64_t GetWeight(int64_t nIntervalBeginning, int64_t nIntervalEnd);

// Resolve the stake modifier and its generating CBlockIndex* for a given source block hash.
// Caller must hold cs_main.
bool GetKernelStakeModifierIndex(uint256 hashBlockFrom, uint64_t& nStakeModifier, const CBlockIndex*& pindexModifier, bool fPrintProofOfStake=false);

// Check whether stake kernel meets hash target using a pre-resolved stake modifier and block metadata.
// Identical preimage and target comparison to CheckStakeKernelHash (zero disk I/O, Scrypt hash, or modifier walk).
bool CheckStakeKernelHashWithModifier(unsigned int nBits, uint64_t nStakeModifier, unsigned int nTimeBlockFrom, unsigned int nTxPrevOffset, unsigned int nTimeTxPrev, int64_t nValueIn, unsigned int nPrevout, unsigned int nTimeTx, uint256& hashProofOfStake, uint256& targetProofOfStake, bool fPrintProofOfStake=false);

// Exact floor((nValueIn * nTimeWeight) / (COIN * 86400)) without OpenSSL BIGNUM heap allocations.
uint64_t ComputeCoinDayWeight(int64_t nValueIn, int64_t nTimeWeight);

// Decode compact nBits once per staking round into 4 little-endian 64-bit limbs.
bool PrepareTargetPerCoinDay(unsigned int nBits, uint64_t targetLimbs[4]);

// Zero-allocation stack-only stake kernel check (identical math & preimage to CheckStakeKernelHashWithModifier).
// Callers confirm any rare passing candidate with CheckStakeKernelHashWithModifier before signing.
bool CheckStakeKernelHashFast(const uint64_t targetLimbs[4], uint64_t nStakeModifier, unsigned int nTimeBlockFrom, unsigned int nTxPrevOffset, unsigned int nTimeTxPrev, int64_t nValueIn, unsigned int nPrevout, unsigned int nTimeTx);

#endif // PPCOIN_KERNEL_H
