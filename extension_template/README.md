# Ladybug Extension Template

A starting point for developing your own Ladybug extension in its own
repository, instead of adding it to the official
[LadybugDB/extensions](https://github.com/LadybugDB/extensions) tree.
It is modelled on DuckDB's
[extension-template](https://github.com/duckdb/extension-template):
copy this directory into a new repository, rename the placeholder
extension, write your code, build, and load the resulting
`.lbug_extension` binary by path.

The example extension registers one scalar function:

```cypher
LOAD EXTENSION '/path/to/libhello.lbug_extension';
RETURN hello('World');
-- Hello, World!
```

## Getting started

Copy the contents of this directory into a new repository, then fetch
Ladybug as a submodule (pinned to the version your extension targets):

```bash
git submodule add https://github.com/LadybugDB/ladybug ladybug
git submodule update --init --recursive
```

Alternatively, point the build at an existing Ladybug checkout with
`-DLADYBUG_SOURCE_DIR=/path/to/ladybug` and skip the submodule.

Rename the placeholder `hello` extension to your own name:

```bash
python3 scripts/bootstrap-template.py myextension
# delete scripts/bootstrap-template.py afterwards
```

## Building

Requires a C++20 compiler, CMake, and (recommended) Ninja and ccache.
On Linux, Ladybug also needs OpenSSL 3 and Python 3; see the
[Ladybug developer guide](https://docs.ladybugdb.com/developer-guide/).

```bash
make            # configure + build (into ./build)
make test       # build, then load the extension and run the smoke test
```

This builds Ladybug itself (from the `ladybug/` submodule) plus:

- `build/ladybug/src/liblbug.so` (the engine library, on Linux)
- `build/libhello.lbug_extension` (your extension)
- `build/hello_extension_test` (smoke-test harness)

Use `make GEN="Unix Makefiles"` if Ninja is not available.

## Running your extension

Load the built binary by absolute or relative path with any Ladybug
client (shell, Python, C++, ...) linked against the same Ladybug
version. From the Ladybug shell in that checkout:

```cypher
LOAD EXTENSION '/path/to/your-repo/build/libhello.lbug_extension';
RETURN hello('World');
```

Loaded-by-path extensions are recorded as `USER` extensions; they are
not installed into, or removed from, the managed extension directory
by `INSTALL`/`UNINSTALL`. See "Installing Through a Proxy" and
"Offline and Pre-Installed Extensions" in Ladybug's
`docs/extensions.md` for the managed-install (`INSTALL ... FROM`)
layouts if you want to distribute through your own extension
repository.

Versioning note: a `.lbug_extension` binary only loads into the
Ladybug extension ABI version it was built against
(`LBUG_EXTENSION_VERSION` in the Ladybug build). Rebuild against the
matching Ladybug submodule pin when you upgrade.

## Writing your extension

- `src/hello_extension.cpp`: `HelloExtension::load()` runs when the
  extension is loaded. Register functions, types, and options there,
  e.g. `extension::ExtensionUtils::addScalarFunc<MyFunction>(db)`.
  The `extern "C"` `init`/`name` functions at the bottom are the entry
  points Ladybug looks up when loading by path; keep them.
- `src/hello_function.*`: the example scalar function. Copy its shape
  (`ScalarFunction::UnaryStringExecFunction<...>`) for a string
  function, or look at the official extensions under `extension/` in
  the Ladybug submodule for table functions, types, file systems, and
  other registration kinds.
- `test/hello_test.cpp`: smoke test that loads the built extension
  into an in-memory database and calls the example function. Extend
  it (or add `.test` files for Ladybug's e2e runner) as you add
  features. `make test` runs it via CTest.

## In-tree use in a Ladybug checkout

Inside a Ladybug checkout this directory is also wired into the
regular build as an example (`BUILD_EXAMPLES=TRUE`, e.g. `make example`
from the Ladybug root), which builds `libhello.lbug_extension` and the
smoke test against the in-tree engine. That keeps the template
compiling against current Ladybug headers; the standalone layout above
is for use in your own repository.

## License

MIT, see [LICENSE](LICENSE).
