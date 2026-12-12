#include <type_traits>

#include "function/gds/gds_frontier.h"
#include <gtest/gtest.h>

using namespace lbug::common;
using namespace lbug::function;

namespace lbug {
namespace testing {

template<typename T>
class FrontierDensityTest : public ::testing::Test {
protected:
    std::unique_ptr<T> makePair(const table_id_map_t<offset_t>& maxOffsets) {
        if constexpr (std::is_same_v<T, SPFrontierPair>) {
            return std::make_unique<T>(std::make_unique<DenseFrontier>(maxOffsets));
        } else {
            return std::make_unique<T>(std::make_unique<DenseFrontier>(maxOffsets),
                std::make_unique<DenseFrontier>(maxOffsets));
        }
    }

    void addNodes(T& pair, table_id_t tableID, offset_t begin, offset_t end) {
        pair.pinNextFrontier(tableID);
        for (auto offset = begin; offset < end; ++offset) {
            pair.addNodeToNextFrontier(nodeID_t{offset, tableID});
        }
    }
};

using FrontierPairTypes = ::testing::Types<SPFrontierPair, DenseSparseDynamicFrontierPair>;
TYPED_TEST_SUITE(FrontierDensityTest, FrontierPairTypes);

// #1834: one extra reachable node must not make a frontier containing about 0.1% of
// the node offsets switch to scanning the entire table at every remaining hop.
TYPED_TEST(FrontierDensityTest, LargeSparseGraphStaysSparseAcrossAbsoluteThreshold) {
    auto pair = this->makePair({{0, 1000000}});
    this->addNodes(*pair, 0, 0, 1000);
    EXPECT_FALSE(pair->needSwitchToDense(1000));
    this->addNodes(*pair, 0, 1000, 1001);
    EXPECT_FALSE(pair->needSwitchToDense(1000));

    this->addNodes(*pair, 0, 1001, 10000);
    EXPECT_FALSE(pair->needSwitchToDense(1000));
    this->addNodes(*pair, 0, 10000, 10001);
    EXPECT_TRUE(pair->needSwitchToDense(1000));
}

TYPED_TEST(FrontierDensityTest, SmallGraphStillUsesAbsoluteThreshold) {
    auto pair = this->makePair({{0, 1002}});
    this->addNodes(*pair, 0, 0, 1000);
    EXPECT_FALSE(pair->needSwitchToDense(1000));
    this->addNodes(*pair, 0, 1000, 1001);
    EXPECT_TRUE(pair->needSwitchToDense(1000));
}

TYPED_TEST(FrontierDensityTest, DensityIncludesAllNodeTables) {
    auto pair = this->makePair({{0, 1000}, {1, 1000000}});
    this->addNodes(*pair, 0, 0, 1000);
    this->addNodes(*pair, 1, 0, 1);
    EXPECT_FALSE(pair->needSwitchToDense(1000));
    this->addNodes(*pair, 1, 1, 9011);
    EXPECT_TRUE(pair->needSwitchToDense(1000));
}

TYPED_TEST(FrontierDensityTest, ExplicitThresholdRemainsALowerBound) {
    auto pair = this->makePair({{0, 1000000}});
    this->addNodes(*pair, 0, 0, 10001);
    EXPECT_FALSE(pair->needSwitchToDense(20000));
    this->addNodes(*pair, 0, 10001, 20001);
    EXPECT_TRUE(pair->needSwitchToDense(20000));
}

TYPED_TEST(FrontierDensityTest, ZeroStillForcesDenseOnNonemptyFrontier) {
    auto pair = this->makePair({{0, 1000000}});
    EXPECT_FALSE(pair->needSwitchToDense(0));
    this->addNodes(*pair, 0, 0, 1);
    EXPECT_TRUE(pair->needSwitchToDense(0));
}

} // namespace testing
} // namespace lbug
