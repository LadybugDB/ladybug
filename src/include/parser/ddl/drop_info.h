#pragma once
#include <string>

#include "common/enums/conflict_action.h"
#include "common/enums/drop_type.h"

namespace lbug {
namespace parser {

struct DropInfo {
    std::string name;
    common::DropType dropType;
    common::ConflictAction conflictAction;
    // Only used for DROP INDEX (TableName.IndexName); empty for other drop types.
    std::string indexName;
    // Attached database name when dropping a table in an attached database; empty for native.
    std::string dbName;
};

} // namespace parser
} // namespace lbug
