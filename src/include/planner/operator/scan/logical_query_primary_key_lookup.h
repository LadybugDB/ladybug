#pragma once

#include "planner/operator/logical_operator.h"

namespace lbug {
namespace planner {

class LogicalQueryPrimaryKeyLookup final : public LogicalOperator {
    static constexpr LogicalOperatorType type_ = LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP;

public:
    LogicalQueryPrimaryKeyLookup(common::table_id_t tableID,
        std::shared_ptr<binder::Expression> nodeID, binder::expression_vector properties,
        std::shared_ptr<binder::Expression> key, f_group_pos outputGroupPos,
        std::shared_ptr<LogicalOperator> child, bool batchKeys = false)
        : LogicalQueryPrimaryKeyLookup{std::vector<common::table_id_t>{tableID}, std::move(nodeID),
              std::move(properties), std::move(key), outputGroupPos, std::move(child), batchKeys} {}

    LogicalQueryPrimaryKeyLookup(std::vector<common::table_id_t> tableIDs,
        std::shared_ptr<binder::Expression> nodeID, binder::expression_vector properties,
        std::shared_ptr<binder::Expression> key, f_group_pos outputGroupPos,
        std::shared_ptr<LogicalOperator> child, bool batchKeys = false, bool keepUnmatched = false)
        : LogicalOperator{type_, std::move(child)}, tableIDs{std::move(tableIDs)},
          nodeID{std::move(nodeID)}, properties{std::move(properties)}, key{std::move(key)},
          outputGroupPos{outputGroupPos}, batchKeys{batchKeys}, keepUnmatched{keepUnmatched} {
        DASSERT(!this->tableIDs.empty());
    }

    void computeFactorizedSchema() override;
    void computeFlatSchema() override;
    std::string getExpressionsForPrinting() const override { return key->toString(); }

    common::table_id_t getTableID() const { return tableIDs[0]; }
    const std::vector<common::table_id_t>& getTableIDs() const { return tableIDs; }
    const std::shared_ptr<binder::Expression>& getNodeID() const { return nodeID; }
    const binder::expression_vector& getProperties() const { return properties; }
    const std::shared_ptr<binder::Expression>& getKey() const { return key; }
    f_group_pos getOutputGroupPos() const { return outputGroupPos; }
    bool getBatchKeys() const { return batchKeys; }
    bool getKeepUnmatched() const { return keepUnmatched; }

    // The child groups that must be flat before the lookup runs. With batchKeys the key's own
    // group stays unflat so one call probes a whole vector of keys; otherwise (and for keys the
    // batched path cannot take) every group the key reads is flattened.
    f_group_pos_set getGroupsPosToFlatten() const {
        return getGroupsPosToFlatten(key, batchKeys, *children[0]->getSchema());
    }
    static f_group_pos_set getGroupsPosToFlatten(const std::shared_ptr<binder::Expression>& key,
        bool batchKeys, const Schema& childSchema);

    std::unique_ptr<LogicalOperator> copy() override {
        return make_unique<LogicalQueryPrimaryKeyLookup>(tableIDs, nodeID, properties, key,
            outputGroupPos, children[0]->copy(), batchKeys, keepUnmatched);
    }

private:
    // Resolves the group the node ID and properties are written into, from the current schema.
    f_group_pos resolveOutputGroupPos() const;

private:
    std::vector<common::table_id_t> tableIDs;
    std::shared_ptr<binder::Expression> nodeID;
    binder::expression_vector properties;
    std::shared_ptr<binder::Expression> key;
    f_group_pos outputGroupPos;
    // Set only where the planner builds a lookup whose key group may stay unflat (a MATCH by
    // primary key, including its correlated OPTIONAL MATCH form). Other lookups (lookup joins,
    // late property fetch, seeded chains) keep today's flatten-all runtime shape.
    bool batchKeys;
    // A row whose key has no match is kept, with NULL properties. Set only on a lookup keyed by
    // the node ID itself, so such a row keeps its node ID.
    bool keepUnmatched;
};

} // namespace planner
} // namespace lbug
