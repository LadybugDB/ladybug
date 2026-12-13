# Working with Extensions

## Available Extensions

The following extensions are available:
- `httpfs` - HTTP file system support
- `duckdb` - DuckDB integration
- `json` - JSON data type and functions
- `postgres` - PostgreSQL connector
- `sqlite` - SQLite connector
- `fts` - Full-text search
- `delta` - Delta Lake format
- `iceberg` - Apache Iceberg format
- `azure` - Azure storage
- `unity_catalog` - Unity Catalog integration
- `vector` - Vector search operations
- `neo4j` - Neo4j connector
- `algo` - Graph algorithms
- `llm` - LLM integration

## Building Extensions

```bash
# Build all extensions
make extension-build

# Build specific extensions
EXTENSION_LIST=vector,json make extension-build

# Debug build with extensions
make extension-debug

# Release build with extensions
make extension-release
```

## Installing Through a Proxy

Extension downloads use proxy settings from environment variables. Ladybug-specific variables take
priority over standard proxy variables:

- `LADYBUG_HTTP_PROXY` for `http://` extension repositories
- `LADYBUG_HTTPS_PROXY` for `https://` extension repositories
- `LADYBUG_ALL_PROXY` as a fallback
- `LADYBUG_NO_PROXY` to bypass the proxy for matching hosts

Standard `http_proxy`, `https_proxy`, `all_proxy`, and `no_proxy` variables are also supported, along
with their uppercase variants. Proxy values may include basic auth, for example
`http://user:pass@proxy.example.com:8080`.

## Offline and Pre-Installed Extensions

Official extensions loaded by name (`LOAD EXTENSION fts` / `LOAD fts`) are always resolved from a
single managed directory under `home_directory`:

```text
{home_directory}/.lbdb/extension/{LBUG_EXTENSION_VERSION}/{platform}/{name}/lib{name}.lbug_extension
```

Shared dependency libraries (for extensions such as `duckdb` and `postgres`) live alongside them in:

```text
{home_directory}/.lbdb/extension/{LBUG_EXTENSION_VERSION}/{platform}/common/
```

Where `{LBUG_EXTENSION_VERSION}` is the engine's build-time extension ABI version (which may differ
from the engine's patch version) and `{platform}` is e.g. `linux_amd64`, `osx_arm64`, or
`win_amd64`. If `LOAD <name>` fails because the extension is not installed, the error message prints
the exact expected path, extension version, and platform.

For air-gapped environments, pre-baked container images, or package managers, there are two offline
workflows:

### 1. Managed Offline Install (`INSTALL ... FROM '<local-path>'`)

Copy an official extension from a local file, local directory, or `file://` URI into the managed
extension directory so subsequent `LOAD <name>` and `UNINSTALL <name>` commands work identically to
online installs:

```cypher
-- Install from a single local extension file (supports both lib<name>.lbug_extension and <name>.lbug_extension)
-- Note: multi-file extensions (e.g. duckdb, postgres) should be installed from a local directory
-- so their _installer, _loader, and common/ shared library dependencies are also copied.
INSTALL fts FROM '/path/to/libfts.lbug_extension';

-- Install from a local repository or packaged extension tree (also supports file:// URIs)
INSTALL duckdb FROM '/opt/ladybug/extension-repo';
INSTALL json FROM 'file:///opt/local/lib/ladybug/extension';

-- Overwrite an already-installed copy
FORCE INSTALL fts FROM '/path/to/libfts.lbug_extension';
```

When given a directory, `INSTALL ... FROM` checks the following layouts in order:

1. Standard mirror layout: `<dir>/v{version}/{platform}/{name}/lib{name}.lbug_extension` (and `common/`)
2. Installed/packaged layout: `<dir>/{version}/{platform}/{name}/lib{name}.lbug_extension` (and `common/`)
3. Platform directory: `<dir>/{name}/lib{name}.lbug_extension` (and `common/`)
4. Flat directory: `<dir>/lib{name}.lbug_extension` or `<dir>/{name}.lbug_extension`

To store or read the managed extension tree under a different root directory (for example, a shared
directory in a container image), set `home_directory` before installing or loading:

```cypher
CALL home_directory = '/opt/ladybug-home';
```

### 2. Unmanaged Explicit-Path Load (`LOAD EXTENSION '<path>'`)

Any `.lbug_extension` binary can also be loaded directly by absolute or relative path without
running `INSTALL`:

```cypher
LOAD EXTENSION '/opt/local/lib/ladybug/extension/0.23.0/osx_arm64/json/libjson.lbug_extension';
```

Extensions loaded by explicit path are recorded as `USER` extensions and are not modified or removed
by `UNINSTALL`.

## Testing Extensions

```bash
# Build and run all extension tests
make extension-test-build
make extension-test

# Build and test specific extension
EXTENSION_LIST=vector make extension-test-build
E2E_TEST_FILES_DIRECTORY=extension/vector/test/test_files ./build/relwithdebinfo/test/runner/e2e_test --gtest_filter="insert.InsertToNonEmpty"
```

## Static Linking

```bash
# Build with statically linked extensions
EXTENSION_LIST=vector,json EXTENSION_STATIC_LINK_LIST=vector,json make extension-test-static-build
make extension-static-link-test
```

## Coverage Testing

```bash
make extension-lcov-build
make extension-lcov
```

## Clean Extension Builds

```bash
make clean-extension
```

## Writing Your Own (Unofficial) Extension

Official extensions live in the `extension/` submodule
([LadybugDB/extensions](https://github.com/LadybugDB/extensions)).
If you want to maintain an extension yourself instead, start from
[`extension_template/`](../extension_template/README.md) in this
repository: copy that directory into its own repository, pin Ladybug
as a submodule, rename the placeholder `hello` extension with
`scripts/bootstrap-template.py`, and build/load the resulting
`lib<name>.lbug_extension` by path:

```bash
make test   # builds Ladybug + the extension, then runs a smoke test
```

```cypher
LOAD EXTENSION '/path/to/libhello.lbug_extension';
RETURN hello('World');
```

Unofficial extensions are not listed in `OFFICIAL_EXTENSION`, are not
downloaded from the official extension repository by `INSTALL <name>`,
and are loaded as `USER` extensions (see "Unmanaged Explicit-Path
Load" above). They only load into the Ladybug extension ABI version
they were built against, so rebuild them when upgrading the Ladybug
submodule pin. This is the same model as DuckDB's
[extension-template](https://github.com/duckdb/extension-template).
