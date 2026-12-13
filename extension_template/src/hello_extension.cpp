#include "hello_extension.h"

#include "hello_function.h"
#include "main/client_context.h"
#include "main/database.h"

namespace lbug {
namespace hello_extension {

void HelloExtension::load(main::ClientContext* context) {
    auto& db = *context->getDatabase();
    extension::ExtensionUtils::addScalarFunc<HelloFunction>(db);
    // Register additional functions, table functions, types, options, ...
    // here. See the official extensions under extension/ in a Ladybug
    // checkout for examples of each kind of registration.
}

} // namespace hello_extension
} // namespace lbug

// Entry points looked up by Ladybug's ExtensionLibLoader (dlsym "init" /
// "name", see src/include/extension/extension.h in the Ladybug sources)
// when a user runs: LOAD EXTENSION '<path-to-libhello.lbug_extension>';
//
// `load` and `install` are optional extra entry points used by the
// loader/installer library convention for official multi-library
// extensions; a single-library user extension only needs these two.
#if defined(_WIN32)
#define INIT_EXPORT __declspec(dllexport)
#else
#define INIT_EXPORT __attribute__((visibility("default")))
#endif

extern "C" {

INIT_EXPORT void init(lbug::main::ClientContext* context) {
    lbug::hello_extension::HelloExtension::load(context);
}

INIT_EXPORT const char* name() { return lbug::hello_extension::HelloExtension::EXTENSION_NAME; }

} // extern "C"
