/* Copyright (c) 2024 Julian Benda
 *
 * This file is part of inkCPP which is released under MIT license.
 * See file LICENSE.txt or go to
 * https://github.com/JBenda/inkcpp for full license details.
 */
#pragma once

#include "system.h"

namespace ink::runtime::internal
{
/**
 * @brief pseudo random number generator based on Linear Congruential Generator (using glibc default
 * values).
 */
class prng
{
	static constexpr uint64_t C = 12345;
	static constexpr uint64_t A = 1103515245;
	static constexpr uint64_t M = 1ul << 31;

public:
	constexpr void srand(uint32_t seed) { _x = seed; }

	constexpr uint32_t rand()
	{
		_x = static_cast<uint32_t>((A * _x + C) % M);
		return _x;
	}

	constexpr uint32_t rand(uint32_t max)
	{
		uint64_t prod = rand();
		prod *= max;
		return static_cast<int32_t>(prod / M);
	}

	constexpr uint32_t get_state() const { return _x; }

	constexpr prng(uint32_t seed)
	    : _x{seed}
	{
	}

	constexpr prng()
	    : prng(1337)
	{
	}

private:
	uint32_t _x;
};

/** Mixes bits via (lowbias32) to allow the usage of counters with P-RNG seeds.
 */
static inline constexpr uint32_t mix_bits(uint32_t x)
{
	x ^= x >> 16;
	x *= 0x7feb352dU;
	x ^= x >> 15;
	x *= 0x846ca68bU;
	x ^= x >> 16;
	return x;
}

/**
 * Element at position @p k of a Fisher-Yates shuffle of [0, n), computed without storing the
 * permutation (O(k^2) time, O(1) memory).
 *
 * Step i of the shuffle swaps positions i and j_i = i + rand(n - i). Position k is final after
 * step k, it then holds the value that was at j_k. Tracing that position back through the swaps
 * of the steps k-1 .. 0 gives its start position, which equals its value.
 */
static inline constexpr uint32_t shuffled_index(uint32_t seed, uint32_t n, uint32_t k)
{
	auto swap_target = [seed, n](uint32_t step) {
		prng     rng(seed);
		uint32_t j = 0;
		for (uint32_t i = 0; i <= step; ++i) {
			j = rng.rand(n - i);
		}
		return step + j;
	};
	uint32_t pos = swap_target(k);
	for (uint32_t i = k; i-- > 0;) {
		const uint32_t j = swap_target(i);
		if (pos == i) {
			pos = j;
		} else if (pos == j) {
			pos = i;
		}
	}
	return pos;
}
} // namespace ink::runtime::internal
