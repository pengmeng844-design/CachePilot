#include "cachepilot/prefix/prefix_cache_index.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <vector>

using cachepilot::prefix::CacheTier;
using cachepilot::prefix::PrefixCacheIndex;

TEST(PrefixCacheIndexTest, ZeroBlockSizeThrows) {
    EXPECT_THROW(PrefixCacheIndex(0), std::invalid_argument);
}

TEST(PrefixCacheIndexTest, IgnoresIncompleteTrailingBlock) {
    PrefixCacheIndex index(4);
    const std::vector<std::int32_t> tokens = {1, 2, 3, 4, 5, 6, 7};

    EXPECT_EQ(index.insert("qwen-7b", "node-a", CacheTier::Device, tokens), 1U);
    EXPECT_EQ(index.indexed_block_count(), 1U);

    const auto hits = index.query("qwen-7b", tokens);
    ASSERT_EQ(hits.size(), 1U);
    EXPECT_EQ(hits[0].instance_id, "node-a");
    EXPECT_EQ(hits[0].hits.device_tokens, 4U);
    EXPECT_EQ(hits[0].hits.total_matched_tokens, 4U);
}

TEST(PrefixCacheIndexTest, PrefixStopsAtFirstMismatch) {
    PrefixCacheIndex index(4);
    const std::vector<std::int32_t> cached = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    index.insert("qwen-7b", "node-a", CacheTier::Device, cached);

    // Block 0 matches, Block 1 differs at token 99, Block 2 matches raw values
    // but must NOT hit because Block 1 broke the causal prefix chain.
    const std::vector<std::int32_t> req = {1, 2, 3, 4, 99, 6, 7, 8, 9, 10, 11, 12};
    const auto hits = index.query("qwen-7b", req);

    ASSERT_EQ(hits.size(), 1U);
    EXPECT_EQ(hits[0].hits.total_matched_tokens, 4U);
}

TEST(PrefixCacheIndexTest, TierCoverageSemanticsNeverDoubleCount) {
    PrefixCacheIndex index(4);
    const std::vector<std::int32_t> block0 = {10, 20, 30, 40};
    const std::vector<std::int32_t> two_blocks = {10, 20, 30, 40, 50, 60, 70, 80};

    index.insert("qwen-7b", "node-a", CacheTier::Device, block0);
    index.insert("qwen-7b", "node-a", CacheTier::CpuShare, two_blocks);

    const auto hits = index.query("qwen-7b", two_blocks);
    ASSERT_EQ(hits.size(), 1U);
    EXPECT_EQ(hits[0].hits.device_tokens, 4U);
    EXPECT_EQ(hits[0].hits.cpu_local_tokens, 4U);
    EXPECT_EQ(hits[0].hits.cpu_share_tokens, 8U);
    EXPECT_EQ(hits[0].hits.disk_tokens, 8U);
    EXPECT_EQ(hits[0].hits.total_matched_tokens, 8U);
}

TEST(PrefixCacheIndexTest, DifferentModelsAreIsolated) {
    PrefixCacheIndex index(4);
    const std::vector<std::int32_t> tokens = {1, 2, 3, 4};
    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);

    EXPECT_TRUE(index.query("llama-8b", tokens).empty());
    EXPECT_EQ(index.query("qwen-7b", tokens).size(), 1U);
}

TEST(PrefixCacheIndexTest, EvictAndClearInstanceCleanUpState) {
    PrefixCacheIndex index(4);
    const std::vector<std::int32_t> tokens = {1, 2, 3, 4, 5, 6, 7, 8};

    index.insert("qwen-7b", "node-a", CacheTier::Device, tokens);
    index.insert("qwen-7b", "node-a", CacheTier::Disk, tokens);

    EXPECT_EQ(index.evict("qwen-7b", "node-a", CacheTier::Device, tokens), 2U);
    auto hits = index.query("qwen-7b", tokens);
    ASSERT_EQ(hits.size(), 1U);
    EXPECT_EQ(hits[0].hits.device_tokens, 0U);
    EXPECT_EQ(hits[0].hits.disk_tokens, 8U);

    index.clear_instance("node-a");
    EXPECT_TRUE(index.query("qwen-7b", tokens).empty());
    EXPECT_EQ(index.indexed_block_count(), 0U);
}