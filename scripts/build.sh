#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
# DuckDB pins for this branch's release line.
source release.env
# Submodule checkouts may omit tags; fetch the release tag before validating it.
if [ ! -e duckdb/.git ]; then
  git submodule update --init duckdb
fi
if ! git -C duckdb rev-parse --verify "refs/tags/$DUCKDB_VERSION" >/dev/null 2>&1; then
  git -C duckdb fetch --depth 1 origin tag "$DUCKDB_VERSION"
fi
if [ "$(git -C duckdb describe --tags --exact-match)" != "$DUCKDB_VERSION" ] || [ "$(git -C duckdb rev-parse HEAD)" != "$DUCKDB_COMMIT" ]; then
  echo "Expected DuckDB $DUCKDB_VERSION in duckdb/ (this is the $RELEASE_BRANCH line)" >&2
  exit 1
fi
# SHELL_EXTENSIONS (e.g. "json") also builds those DuckDB extensions into the shell.
# The integration tests need json: without it, -json prints nested values as text.
link=()
if [ -n "${SHELL_EXTENSIONS:-}" ]; then
  link=(-DBUILD_EXTENSIONS="$SHELL_EXTENSIONS" -DSTATICALLY_LINK_EXTENSIONS="core_functions $SHELL_EXTENSIONS")
fi
# Stamp the release version explicitly. DuckDB 2.0 no longer derives it from git
# tags, and official binaries reject artifacts stamped as dev builds.
cmake -S duckdb -B build/release -DCMAKE_BUILD_TYPE=Release \
  -DDUCKDB_EXTENSION_CONFIGS="$PWD/extension_config.cmake" \
  -DOVERRIDE_GIT_DESCRIBE="$DUCKDB_VERSION" -DBUILD_UNITTESTS=OFF -DDISABLE_BUILTIN_EXTENSIONS=ON \
  -DEXTENSION_STATIC_BUILD="${EXTENSION_STATIC_BUILD:-OFF}" ${link[@]+"${link[@]}"}
cmake --build build/release --target decide_loadable_extension -j "${BUILD_JOBS:-4}"
