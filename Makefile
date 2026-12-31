BUILD ?= build$(if $(SANITIZE),/$(SANITIZE))
ABI_DIR ?= include
CPPFLAGS += -Iinclude -Isrc
WARN := -Wall -Wextra -Werror -pedantic
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++20 $(WARN) -ffp-contract=fast -pthread
SIMD := -mavx2 -mfma
STATIC_CRYPTO := $(shell pkg-config --static --libs libcrypto 2>/dev/null)
ifneq ($(STATIC_CRYPTO),)
CRYPTO ?= -Wl,-Bstatic $(STATIC_CRYPTO) -Wl,-Bdynamic
else
CRYPTO ?= -l:libcrypto.so.3
endif
RUNTIME := -static-libstdc++ -static-libgcc
DAEMON := $(BUILD)/openwsg-acceld
TEST_ENGINE := $(BUILD)/test_engine.so
TEST_GPU_ENGINE := $(BUILD)/test_async_gpu_engine.so
TESTS := $(addprefix $(BUILD)/,scheduler integration check_gate adversarial control model_store)
CLIENT := $(BUILD)/client.so
ABI := $(ABI_DIR)/wsg_compute_abi.h
ENGINE_ABI := include/native/wsg_accel_engine_abi.h

ENGINE_LINK := -Wl,-Bsymbolic -Wl,--no-undefined
ifneq ($(SANITIZE),)
SAN := -fsanitize=$(SANITIZE)
CXXFLAGS += $(SAN) -fno-sanitize-recover=all -fno-omit-frame-pointer -g1 -DWSG_SANITIZED
RUNTIME := $(SAN)
ENGINE_LINK := -Wl,-Bsymbolic
endif

.PHONY: all tests check test wire symbols clean
all: $(DAEMON)
clean:
	rm -rf $(BUILD)
tests: wire $(TESTS) $(CLIENT) $(TEST_ENGINE) $(TEST_GPU_ENGINE) $(BUILD)/fixture-acceld $(DAEMON)
check test: tests
	$(DAEMON) --self-test --engine $(TEST_ENGINE)
	$(DAEMON) --self-test --engine $(TEST_GPU_ENGINE)
	$(BUILD)/model_store
	$(BUILD)/adversarial
	$(BUILD)/control
	$(BUILD)/scheduler $(TEST_ENGINE) $(TEST_GPU_ENGINE)
	$(BUILD)/integration $(BUILD)/fixture-acceld $(TEST_ENGINE) $(TEST_GPU_ENGINE) $(BUILD)/check_gate

$(BUILD):
	mkdir -p "$@"

wire: $(ABI) $(ENGINE_ABI)
ifneq ($(ABI_DIR),include)
	cmp $(ABI) include/wsg_compute_abi.h
	@for h in include/native/*.h; do cmp "$$h" "$(ABI_DIR)/$${h##*/}" || exit 1; done
	$(CXX) -I$(ABI_DIR) -I$(ABI_DIR)/.. $(CXXFLAGS) -fsyntax-only tests/abi_layout.cpp
endif
	$(CC) -std=c11 $(WARN) -x c -include $(ABI) -fsyntax-only /dev/null
	$(CC) -std=c11 $(WARN) -Iinclude -x c -include $(ENGINE_ABI) -fsyntax-only /dev/null
	$(CXX) -std=c++17 $(WARN) -x c++ -include $(ABI) -fsyntax-only /dev/null
	$(CXX) -std=c++17 $(WARN) -Iinclude -x c++ -include $(ENGINE_ABI) -fsyntax-only /dev/null
	$(CXX) -Iinclude $(CXXFLAGS) -fsyntax-only tests/abi_layout.cpp

symbols: $(DAEMON)
	@LC_ALL=C readelf -dVW $< | awk '\
	    /NEEDED/ {print; libs++; if ($$NF !~ /^\[(lib(c|m)\.so\.6|ld-linux-x86-64\.so\.2)\]$$/) exit 1} \
	    /Name:/ { \
	        split($$3,v,"."); \
	        if ($$3 !~ /^GLIBC_2\.[0-9]+(\.[0-9]+)?$$/ || v[2]+0 > 42 || (v[2]==42 && v[3])) exit 1; \
	        if (v[2]+0 > max) max=v[2]+0 \
	    } \
	    END {if (!libs || !max) exit 1; print "highest GLIBC minor:", max}'

$(BUILD)/%.o: src/%.cpp $(ABI) $(ENGINE_ABI) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/fixture.o: src/acceld_main.cpp $(ABI) $(ENGINE_ABI) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DWSG_TEST_CAPACITY -MMD -MP -c $< -o $@

$(DAEMON): $(BUILD)/acceld_main.o
$(BUILD)/fixture-acceld: $(BUILD)/fixture.o
$(DAEMON) $(BUILD)/fixture-acceld:
	$(CXX) $(LDFLAGS) -pthread $(RUNTIME) $^ $(CRYPTO) -o $@

$(TEST_ENGINE): tests/test_engine.cpp $(ABI) $(ENGINE_ABI) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -fPIC -fvisibility=hidden -shared $(ENGINE_LINK) \
	    $(RUNTIME) $< -o $@

$(TEST_GPU_ENGINE): tests/test_async_gpu_engine.cpp $(ABI) $(ENGINE_ABI) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -fPIC -fvisibility=hidden -shared $(ENGINE_LINK) \
	    $(RUNTIME) $< -o $@

$(BUILD)/scheduler $(BUILD)/adversarial $(BUILD)/integration: private CPPFLAGS += -DWSG_TEST_CAPACITY
$(BUILD)/scheduler $(BUILD)/integration $(BUILD)/model_store: LDLIBS += $(CRYPTO)
$(TESTS): $(BUILD)/%: tests/%.cpp $(ABI) $(ENGINE_ABI) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SIMD) -MMD -MP $(LDFLAGS) $< $(LDLIBS) -o $@

$(CLIENT): tests/client_exports.cpp $(ABI) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(WARN) $(SIMD) -O2 -std=c++17 -fno-exceptions -fno-rtti -MMD -MP \
	    -fPIC -shared -Wl,-z,now,-z,defs $< -o $@

-include $(wildcard $(BUILD)/*.d)
