# Convenience wrapper around CMake for standalone use of this template
# (i.e. after copying this directory into its own repository).
#
#   make            build the extension and the test harness
#   make test       build, then load the extension and run the smoke test
#   make clean      remove the build directory
#
# Extra CMake flags can be passed through EXTRA_CMAKE_FLAGS, e.g.
#   make EXTRA_CMAKE_FLAGS="-DLADYBUG_SOURCE_DIR=/path/to/ladybug"
BUILD_DIR ?= build
BUILD_TYPE ?= Release
EXTRA_CMAKE_FLAGS ?=
GEN ?= Ninja

.PHONY: all test clean
all:
	cmake -B $(BUILD_DIR) -G "$(GEN)" -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) $(EXTRA_CMAKE_FLAGS) .
	cmake --build $(BUILD_DIR) --config $(BUILD_TYPE)

test: all
	ctest --test-dir $(BUILD_DIR) --output-on-failure

clean:
	rm -rf $(BUILD_DIR)
