#include "extension/catalog_extension.h"

namespace lbug {
namespace extension {

void CatalogExtension::invalidateCache() {
    {
        std::unique_lock lck{tablesSwapMtx};
        tables = std::make_unique<catalog::CatalogSet>(this);
        init();
    }
    incrementVersion();
}

} // namespace extension
} // namespace lbug
