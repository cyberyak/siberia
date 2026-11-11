CC = clang
CFLAGS = -std=c11 -O2 -Wall -Wextra -Werror -Iinclude
FRAMEWORKS = -framework CoreFoundation -framework IOSurface
all: build/libsiberia.a build/test_siberia build/test_cv build/test_audio build/test_deck build/test_stagelinq build/test_map build/stagelinq build/bench build/pattern build/cv build/audio build/cv-osc
build:
	mkdir -p build
build/siberia.o: src/siberia.c include/siberia.h src/internal.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_cv.o: src/siberia_cv.c include/siberia_cv.h include/siberia.h src/internal.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_audio.o: src/siberia_audio.c include/siberia_audio.h include/siberia.h src/internal.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_deck.o: src/siberia_deck.c include/siberia_deck.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_stagelinq.o: src/siberia_stagelinq.c include/siberia_stagelinq.h include/siberia_deck.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_stagelinq_io.o: src/siberia_stagelinq_io.c include/siberia_stagelinq.h include/siberia_deck.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/siberia_map.o: src/siberia_map.c include/siberia_map.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/libsiberia.a: build/siberia.o build/siberia_cv.o build/siberia_audio.o build/siberia_deck.o build/siberia_stagelinq.o build/siberia_stagelinq_io.o build/siberia_map.o
	libtool -static -o $@ $^
build/test_siberia: test/test_siberia.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a $(FRAMEWORKS) -o $@
# The same tests with the race deliberately widened, then with the protection removed.
build/test_yield: test/test_siberia.c src/siberia.c include/siberia.h | build
	$(CC) $(CFLAGS) -DSIBERIA_TEST_YIELD test/test_siberia.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_broken: test/test_siberia.c src/siberia.c include/siberia.h | build
	$(CC) $(CFLAGS) -DSIBERIA_TEST_YIELD -DSIBERIA_TEST_NO_RECHECK test/test_siberia.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_slot_count: test/test_slot_count.c src/siberia.c include/siberia.h src/internal.h | build
	$(CC) $(CFLAGS) test/test_slot_count.c $(FRAMEWORKS) -o $@
CV_SOURCES = test/test_cv.c src/siberia_cv.c src/siberia.c include/siberia_cv.h include/siberia.h src/internal.h
build/test_cv: test/test_cv.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a $(FRAMEWORKS) -o $@
build/test_cv_count: test/test_cv_count.c src/siberia_cv.c src/siberia.c include/siberia_cv.h src/internal.h | build
	$(CC) $(CFLAGS) -fsanitize=address test/test_cv_count.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_audio: test/test_audio.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a $(FRAMEWORKS) -o $@
AUDIO_SOURCES = test/test_audio.c src/siberia_audio.c src/siberia.c include/siberia_audio.h include/siberia.h src/internal.h
build/test_audio_yield: $(AUDIO_SOURCES) | build
	$(CC) $(CFLAGS) -DSIBERIA_AUDIO_TEST_YIELD test/test_audio.c src/siberia_audio.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_audio_broken: $(AUDIO_SOURCES) | build
	$(CC) $(CFLAGS) -DSIBERIA_AUDIO_TEST_YIELD -DSIBERIA_AUDIO_TEST_NO_RECHECK test/test_audio.c src/siberia_audio.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_deck: test/test_deck.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a $(FRAMEWORKS) -lm -o $@
build/test_stagelinq: test/test_stagelinq.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a -lm -o $@
build/test_map: test/test_map.c build/libsiberia.a
	$(CC) $(CFLAGS) $< build/libsiberia.a -o $@
build/stagelinq: tools/stagelinq.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/stagelinq.c build/libsiberia.a -lm -o $@
build/test_cv_yield: $(CV_SOURCES) | build
	$(CC) $(CFLAGS) -DSIBERIA_CV_TEST_YIELD test/test_cv.c src/siberia_cv.c src/siberia.c $(FRAMEWORKS) -o $@
build/test_cv_broken: $(CV_SOURCES) | build
	$(CC) $(CFLAGS) -DSIBERIA_CV_TEST_YIELD -DSIBERIA_CV_TEST_NO_RECHECK test/test_cv.c src/siberia_cv.c src/siberia.c $(FRAMEWORKS) -o $@
test: all build/test_cv_count build/test_bridge build/test_dj build/test_osc_listen build/test_slot_count build/test_yield build/test_broken build/test_cv_yield build/test_cv_broken build/test_audio_yield build/test_audio_broken
	build/test_siberia
	build/test_slot_count
	build/test_yield stress
	build/test_broken expect-tears
	build/test_cv
	build/test_cv_count
	build/test_audio
	build/test_audio_yield stress
	build/test_audio_yield header
	build/test_audio_broken expect-tears
	build/test_deck
	build/test_stagelinq
	build/test_map
	build/test_cv_yield stress
	build/test_cv_broken expect-tears
	test/test_cv_osc.sh
	build/test_bridge
	build/test_dj
	build/test_osc_listen
# Just the audio tests, with the yield and broken builds.
test-audio: build/test_audio build/test_audio_yield build/test_audio_broken
	build/test_audio
	build/test_audio_yield stress
	build/test_audio_yield header
	build/test_audio_broken expect-tears
.PHONY: all test test-audio
build/bench: tools/bench.m build/libsiberia.a
	$(CC) -O2 -Iinclude -fobjc-arc tools/bench.m build/libsiberia.a $(FRAMEWORKS) -framework Foundation -framework Metal -o $@
build/pattern: tools/pattern.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/pattern.c build/libsiberia.a $(FRAMEWORKS) -o $@
build/cv: tools/cv.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/cv.c build/libsiberia.a $(FRAMEWORKS) -o $@
build/audio: tools/audio.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/audio.c build/libsiberia.a $(FRAMEWORKS) -framework AudioToolbox -framework CoreAudio -lm -o $@
build/audio-bench: tools/audio_bench.c build/libsiberia.a
	$(CC) $(CFLAGS) tools/audio_bench.c build/libsiberia.a $(FRAMEWORKS) -framework AudioToolbox -framework CoreAudio -o $@
# The audio latency table (about 3 minutes) and, separately, the 10 minute soak. Neither is in make test.
bench-audio: build/audio-bench
	build/audio-bench run --secs 60
	build/audio-bench matrix --secs 10
soak-audio: build/audio-bench
	build/audio-bench soak
.PHONY: bench-audio soak-audio
build/cv-osc: tools/cv_osc.c tools/osc_listen.h build/libsiberia.a build/libsiberia_bus.a
	$(CC) $(CFLAGS) tools/cv_osc.c build/libsiberia.a build/libsiberia_bus.a $(FRAMEWORKS) -o $@
# The binding, under plain Node. It uses the Electron test's Node and build.
NODE = experiments/electron-test/.tools/node-v26.13.0-darwin-arm64/bin/node
test-binding:
	experiments/electron-test/build.sh
	$(NODE) bindings/electron/test.js experiments/electron-test/build/addon.node
.PHONY: test-binding
# Siberia Video shared library for the Python binding (SIB-19).
build/libsiberia.dylib: src/siberia.c include/siberia.h | build
	$(CC) $(CFLAGS) -dynamiclib -fPIC src/siberia.c -framework CoreFoundation -framework IOSurface -o $@
test-python-video: build/libsiberia.dylib
	python3 bindings/python/test_video.py
.PHONY: test-python-video
# Siberia Bus (docs/bus-spec.md): library, monitor, shared lib for the bindings, tests.
build/siberia_bus.o: src/siberia_bus.c src/siberia_bus_shm.h include/siberia_bus.h src/siberia_map.c include/siberia_map.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/libsiberia_bus.a: build/siberia_bus.o
	libtool -static -o $@ $^
build/libsiberia_bus.dylib: src/siberia_bus.c src/siberia_bus_shm.h include/siberia_bus.h src/siberia_map.c include/siberia_map.h | build
	$(CC) $(CFLAGS) -dynamiclib -fPIC src/siberia_bus.c -o $@
build/bus-monitor: tools/bus_monitor.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) tools/bus_monitor.c build/libsiberia_bus.a -o $@
build/test_bus: test/test_bus.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_bus.c build/libsiberia_bus.a -o $@
# Loopback multicast; BUS_CLOCK_SECONDS=600 runs the full 10 minute clock check.
BUS_CLOCK_SECONDS ?= 20
build/test_busmap: test/test_busmap.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_busmap.c build/libsiberia_bus.a -o $@
test-busmap: build/test_busmap
	build/test_busmap
.PHONY: test-busmap
build/test_bus_shm: test/test_bus_shm.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_bus_shm.c build/libsiberia_bus.a -o $@
# Shared-memory transport (SIB-29): shm, then the two UDP fallbacks.
test-bus-shm: build/test_bus_shm
	build/test_bus_shm shm
	build/test_bus_shm udp
	build/test_bus_shm nodir
build/test_bus_state: test/test_bus_state.c build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_bus_state.c build/libsiberia_bus.a -o $@
# STATE message (SIB-38): over shared memory, then UDP only.
test-bus-state: build/test_bus_state
	build/test_bus_state shm
	build/test_bus_state udp
test-bus: build/test_bus build/bus-monitor build/libsiberia_bus.dylib build/test_bus_state
	build/test_bus $(BUS_CLOCK_SECONDS)
	build/test_bus_state shm
	build/test_bus_state udp
	python3 bindings/python/test_bus.py
	python3 bindings/python/test_state.py
	python3 bindings/python/test_map.py
	python3 bindings/python/test_utf8.py
test-bus-node: build/libsiberia_bus.a
	$(MAKE) -s build/siberia_bus_node.node
	node bindings/node/test.js build/siberia_bus_node.node
	node bindings/node/test_state.js build/siberia_bus_node.node
	node bindings/node/test_map.js build/siberia_bus_node.node
NODE_INCLUDE ?= $(shell dirname $$(dirname $$(command -v node)))/include/node
build/siberia_bus_node.node: bindings/node/siberia_bus_node.c build/libsiberia_bus.a
	$(CC) -std=c11 -O2 -Wall -Wextra -Iinclude -I$(NODE_INCLUDE) -DNODE_GYP_MODULE_NAME=siberia_bus_node -bundle -undefined dynamic_lookup bindings/node/siberia_bus_node.c build/libsiberia_bus.a -o $@
.PHONY: test-bus test-bus-node test-bus-shm test-bus-state
# OSC and MIDI bridges (docs/bridge.md): logic library, test, tool.
build/siberia_bridge.o: src/siberia_bridge.c include/siberia_bridge.h include/siberia_bus.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/test_bridge: test/test_bridge.c build/siberia_bridge.o build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_bridge.c build/siberia_bridge.o build/libsiberia_bus.a -o $@
build/bus-bridge: tools/bus_bridge.c tools/osc_listen.h build/siberia_bridge.o build/libsiberia_bus.a
	$(CC) $(CFLAGS) -Wno-deprecated-declarations tools/bus_bridge.c build/siberia_bridge.o build/libsiberia_bus.a -framework CoreMIDI -framework CoreFoundation -o $@
build/test_osc_listen: test/test_osc_listen.c tools/osc_listen.h build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_osc_listen.c build/libsiberia_bus.a -o $@
test-bridge: build/test_bridge build/bus-bridge build/test_osc_listen
	build/test_bridge
	build/test_osc_listen
.PHONY: test-bridge

# OS2L and MIDI clock bridges (docs/dj-sync.md): logic library, test, tool.
build/siberia_dj.o: src/siberia_dj.c include/siberia_dj.h include/siberia_bus.h include/siberia_deck.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/test_dj: test/test_dj.c build/siberia_dj.o build/siberia_deck.o build/libsiberia_bus.a
	$(CC) $(CFLAGS) test/test_dj.c build/siberia_dj.o build/siberia_deck.o build/libsiberia_bus.a -lm -o $@
build/bus-dj: tools/bus_dj.c build/siberia_dj.o build/siberia_deck.o build/siberia_bridge.o build/libsiberia_bus.a
	$(CC) $(CFLAGS) -Wno-deprecated-declarations tools/bus_dj.c build/siberia_dj.o build/siberia_deck.o build/siberia_bridge.o build/libsiberia_bus.a -lm -framework CoreMIDI -framework CoreFoundation -o $@
test-dj: build/test_dj build/bus-dj
	build/test_dj
.PHONY: test-dj
