CC = clang
CFLAGS = -std=c11 -O2 -Wall -Wextra -Werror -Iinclude
FRAMEWORKS = -framework CoreFoundation -framework IOSurface
all: build/libsiberia.a build/test_siberia build/test_cv build/bench build/pattern build/cv build/cv-osc
build:
	mkdir -p build
build/siberia.o: src/siberia.c include/siberia.h src/internal.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_cv.o: src/siberia_cv.c include/siberia_cv.h include/siberia.h src/internal.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/libsiberia.a: build/siberia.o build/siberia_cv.o
	libtool -static -o $@ $^
build/test_siberia: test/test_siberia.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a $(FRAMEWORKS) -o $@
# The same tests with the race deliberately widened, then with the protection removed.
build/test_yield: test/test_siberia.c src/siberia.c include/siberia.h | build
	$(CC) $(CFLAGS) -DSIBERIA_TEST_YIELD test/test_siberia.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_broken: test/test_siberia.c src/siberia.c include/siberia.h | build
	$(CC) $(CFLAGS) -DSIBERIA_TEST_YIELD -DSIBERIA_TEST_NO_RECHECK test/test_siberia.c src/siberia.c $(FRAMEWORKS) -o $@
CV_SOURCES = test/test_cv.c src/siberia_cv.c src/siberia.c include/siberia_cv.h include/siberia.h src/internal.h
build/test_cv: test/test_cv.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a $(FRAMEWORKS) -o $@
build/test_cv_yield: $(CV_SOURCES) | build
	$(CC) $(CFLAGS) -DSIBERIA_CV_TEST_YIELD test/test_cv.c src/siberia_cv.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_cv_broken: $(CV_SOURCES) | build
	$(CC) $(CFLAGS) -DSIBERIA_CV_TEST_YIELD -DSIBERIA_CV_TEST_NO_RECHECK test/test_cv.c src/siberia_cv.c src/siberia.c $(FRAMEWORKS) -o $@
test: all build/test_yield build/test_broken build/test_cv_yield build/test_cv_broken
	build/test_siberia
	build/test_yield stress
	build/test_broken expect-tears
	build/test_cv
	build/test_cv_yield stress
	build/test_cv_broken expect-tears
	test/test_cv_osc.sh
.PHONY: all test
build/bench: tools/bench.m build/libsiberia.a
	$(CC) -O2 -Iinclude -fobjc-arc tools/bench.m build/libsiberia.a $(FRAMEWORKS) -framework Foundation -framework Metal -o $@
build/pattern: tools/pattern.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/pattern.c build/libsiberia.a $(FRAMEWORKS) -o $@
build/cv: tools/cv.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/cv.c build/libsiberia.a $(FRAMEWORKS) -o $@
build/cv-osc: tools/cv_osc.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/cv_osc.c build/libsiberia.a $(FRAMEWORKS) -o $@
# The binding, under plain Node. It uses the Electron test's Node and build.
NODE = experiments/electron-test/.tools/node-v26.13.0-darwin-arm64/bin/node
test-binding:
	experiments/electron-test/build.sh
	$(NODE) bindings/electron/test.js experiments/electron-test/build/addon.node
.PHONY: test-binding
# Siberia Bus (docs/bus-spec.md): library, monitor, shared lib for the bindings, tests.
build/siberia_bus.o: src/siberia_bus.c include/siberia_bus.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/libsiberia_bus.a: build/siberia_bus.o
	libtool -static -o $@ $^
build/libsiberia_bus.dylib: src/siberia_bus.c include/siberia_bus.h | build
	$(CC) $(CFLAGS) -dynamiclib -fPIC src/siberia_bus.c -o $@
build/bus-monitor: tools/bus_monitor.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) tools/bus_monitor.c build/libsiberia_bus.a -o $@
build/test_bus: test/test_bus.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_bus.c build/libsiberia_bus.a -o $@
# Loopback multicast; BUS_CLOCK_SECONDS=600 runs the full 10 minute clock check.
BUS_CLOCK_SECONDS ?= 20
test-bus: build/test_bus build/bus-monitor build/libsiberia_bus.dylib
	build/test_bus $(BUS_CLOCK_SECONDS)
	python3 bindings/python/test_bus.py
test-bus-node: build/libsiberia_bus.a
	$(MAKE) -s build/siberia_bus_node.node
	node bindings/node/test.js build/siberia_bus_node.node
NODE_INCLUDE ?= $(shell dirname $$(dirname $$(command -v node)))/include/node
build/siberia_bus_node.node: bindings/node/siberia_bus_node.c build/libsiberia_bus.a
	$(CC) -std=c11 -O2 -Wall -Wextra -Iinclude -I$(NODE_INCLUDE) -DNODE_GYP_MODULE_NAME=siberia_bus_node -bundle -undefined dynamic_lookup bindings/node/siberia_bus_node.c build/libsiberia_bus.a -o $@
.PHONY: test-bus test-bus-node
