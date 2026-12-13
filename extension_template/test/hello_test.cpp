// Minimal smoke test for the template extension.
//
// Usage: hello_extension_test <path-to-libhello.lbug_extension>
//
// Opens an in-memory database, loads the extension by path (the same way
// a user would with `LOAD EXTENSION '<path>'`), calls the example
// function, and exits non-zero if anything fails. Registering this
// executable with CTest (see CMakeLists.txt) makes `ctest` / `make test`
// run it.

#include <iostream>
#include <memory>
#include <string>

#include "main/connection.h"
#include "main/database.h"

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "usage: hello_extension_test <path-to-libhello.lbug_extension>\n";
        return 1;
    }
    const std::string extensionPath = argv[1];

    auto database = std::make_unique<lbug::main::Database>(":memory:");
    auto connection = std::make_unique<lbug::main::Connection>(database.get());

    auto loadResult = connection->query("LOAD EXTENSION '" + extensionPath + "';");
    if (!loadResult->isSuccess()) {
        std::cerr << "LOAD EXTENSION failed: " << loadResult->getErrorMessage() << "\n";
        return 1;
    }

    auto result = connection->query("RETURN hello('World');");
    if (!result->isSuccess()) {
        std::cerr << "query failed: " << result->getErrorMessage() << "\n";
        return 1;
    }
    const auto output = result->toString();
    std::cout << output << "\n";
    if (output.find("Hello, World!") == std::string::npos) {
        std::cerr << "unexpected output: expected it to contain 'Hello, World!'\n";
        return 1;
    }

    std::cout << "hello extension test passed\n";
    return 0;
}
