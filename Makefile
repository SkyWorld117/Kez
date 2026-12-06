ifndef KEZ_WORKDIR
$(error KEZ_WORKDIR is not set; source setup-env.sh first)
endif

KEZ_SYSTEM ?= $(KEZ_WORKDIR)/env/system

ifeq ($(origin CXX), default)
CXX := $(KEZ_SYSTEM)/bin/g++
endif
ifeq ($(origin AR), default)
AR := $(shell $(CXX) -print-prog-name=gcc-ar)
endif

CPPFLAGS := -Iinclude -I$(KEZ_SYSTEM)/include -DKEZ_SOURCE_DIR=\"$(CURDIR)\"
CXXFLAGS ?= -O3 -flto
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -MMD -MP
LDFLAGS := -L$(KEZ_SYSTEM)/lib -L$(KEZ_SYSTEM)/lib64 \
	-Wl,-rpath,$(KEZ_SYSTEM)/lib -Wl,-rpath,$(KEZ_SYSTEM)/lib64
LDLIBS := $(KEZ_SYSTEM)/lib64/libyaml-cpp.a
TEST_LDLIBS := -lgtest -lgtest_main -pthread

SRC_DIR := src
OBJ_DIR := obj
LIB_DIR := lib
BIN_DIR := bin

LIB_SOURCES := \
	$(SRC_DIR)/image/builder.cpp \
	$(SRC_DIR)/image/system.cpp \
	$(SRC_DIR)/runtime/compatibility.cpp \
	$(SRC_DIR)/runtime/compiler.cpp \
	$(SRC_DIR)/runtime/compiler_wrapper.cpp \
	$(SRC_DIR)/runtime/native_compiler.cpp \
	$(SRC_DIR)/runtime/elf_runtime.cpp \
	$(SRC_DIR)/cmdline_parser/cmdline_parser.cpp \
	$(SRC_DIR)/cmdline_parser/traverse.cpp \
	$(SRC_DIR)/database/build_parser.cpp \
	$(SRC_DIR)/database/config.cpp \
	$(SRC_DIR)/database/config_parser.cpp \
	$(SRC_DIR)/database/config_selector.cpp \
	$(SRC_DIR)/database/condition_parser.cpp \
	$(SRC_DIR)/database/database.cpp \
	$(SRC_DIR)/database/parser_utils.cpp \
	$(SRC_DIR)/database/patch_rules.cpp \
	$(SRC_DIR)/database/source_parser.cpp \
	$(SRC_DIR)/dependency_resolver/advisor.cpp \
	$(SRC_DIR)/dependency_resolver/optional_dependencies.cpp \
	$(SRC_DIR)/dependency_resolver/requirements.cpp \
	$(SRC_DIR)/dependency_resolver/resolve_dependencies.cpp \
	$(SRC_DIR)/dependency_resolver/toposort.cpp \
	$(SRC_DIR)/factory/factory.cpp \
	$(SRC_DIR)/uconf_parser/build_provenance.cpp \
	$(SRC_DIR)/uconf_parser/command_renderer.cpp \
	$(SRC_DIR)/uconf_parser/condition_evaluator.cpp \
	$(SRC_DIR)/uconf_parser/configuration_evaluator.cpp \
	$(SRC_DIR)/uconf_parser/dependency_edges.cpp \
	$(SRC_DIR)/uconf_parser/source_commands.cpp \
	$(SRC_DIR)/uconf_parser/template_resolver.cpp \
	$(SRC_DIR)/uconf_parser/user_config_parser.cpp \
	$(SRC_DIR)/rebuild/rebuild.cpp \
	$(SRC_DIR)/uconf_generator/config_transformer.cpp \
	$(SRC_DIR)/uconf_generator/configurations_filter.cpp \
	$(SRC_DIR)/uconf_generator/environment_filter.cpp \
	$(SRC_DIR)/uconf_generator/options_filter.cpp \
	$(SRC_DIR)/uconf_generator/stages_filter.cpp \
	$(SRC_DIR)/uconf_generator/uconf_generator.cpp \
	$(SRC_DIR)/cli/argparse.cpp \
	$(SRC_DIR)/cli/bash_completion.cpp \
	$(SRC_DIR)/cli/environment.cpp \
	$(SRC_DIR)/cli/factory.cpp \
	$(SRC_DIR)/cli/init.cpp \
	$(SRC_DIR)/cli/image.cpp \
	$(SRC_DIR)/cli/install.cpp \
	$(SRC_DIR)/cli/packages.cpp \
	$(SRC_DIR)/cli/cli_utils.cpp \
	$(SRC_DIR)/cli/compiler.cpp \
	$(SRC_DIR)/tui/model.cpp \
	$(SRC_DIR)/tui/selection.cpp \
	$(SRC_DIR)/tui/theme.cpp \
	$(SRC_DIR)/tui/presentation.cpp \
	$(SRC_DIR)/tui/terminal.cpp \
	$(SRC_DIR)/tui/jobs.cpp \
	$(SRC_DIR)/tui/build_output.cpp \
	$(SRC_DIR)/tui/tui.cpp \
	$(SRC_DIR)/utils/bash_utils.cpp \
	$(SRC_DIR)/utils/file_utils.cpp \
	$(SRC_DIR)/utils/os_release.cpp \
	$(SRC_DIR)/utils/process.cpp \
	$(SRC_DIR)/utils/string_utils.cpp \
	$(SRC_DIR)/utils/terminal_ui.cpp \
	$(SRC_DIR)/utils/yaml_utils.cpp
LIB_OBJECTS := $(LIB_SOURCES:$(SRC_DIR)/%.cpp=$(OBJ_DIR)/%.o)
CLI_SOURCES := \
	$(SRC_DIR)/main.cpp \
	$(SRC_DIR)/cli/cli.cpp
CLI_OBJECTS := $(CLI_SOURCES:$(SRC_DIR)/%.cpp=$(OBJ_DIR)/%.o)
COMPLETION_SOURCE := $(SRC_DIR)/bash_completion_main.cpp
COMPLETION_OBJECT := $(OBJ_DIR)/bash_completion_main.o
TEST_SOURCES := \
	tests/compiler_test.cpp \
	tests/image_test.cpp \
	tests/image_command_test.cpp \
	tests/runtime_integration_test.cpp \
	tests/runtime_test.cpp \
	tests/bash_completion_test.cpp \
	tests/cmdline_parser_test.cpp \
	tests/database_test.cpp \
	tests/dependency_resolver_test.cpp \
	tests/factory_test.cpp \
	tests/rebuild_test.cpp \
	tests/cli_argparse_test.cpp \
	tests/cli_commands_test.cpp \
	tests/cli_utils_test.cpp \
	tests/tui_test.cpp \
	tests/unpack_test.cpp \
	tests/utils_test.cpp \
	tests/setup_env_test.cpp \
	tests/uconf_parser_test.cpp \
	tests/uconf_generator_test.cpp
TEST_OBJECTS := $(TEST_SOURCES:%.cpp=$(OBJ_DIR)/%.o)
LIBRARY := $(LIB_DIR)/libkez.a
TEST_BINARY := $(BIN_DIR)/kez_tests
CLI_BINARY := $(BIN_DIR)/kez
COMPLETION_BINARY := $(BIN_DIR)/kez_completion
PRINT_BINARY := $(BIN_DIR)/kez_print
RUNTIME_BINARY := $(BIN_DIR)/kez_runtime

.DEFAULT_GOAL := all

.PHONY: all test clean distclean format runtime-tool

all: $(LIBRARY) $(CLI_BINARY) $(COMPLETION_BINARY) $(PRINT_BINARY) $(RUNTIME_BINARY)

test: $(TEST_BINARY) $(RUNTIME_BINARY) $(CLI_BINARY)
	$(TEST_BINARY)

# Keep the runtime tool independent of dynamic libraries, including its metadata parser.
# A static executable can repair an inflated image before its interpreter paths
# and embedded installation prefixes have been relocated.
runtime-tool: $(RUNTIME_BINARY)

$(RUNTIME_BINARY): $(OBJ_DIR)/runtime_main.o $(filter $(OBJ_DIR)/runtime/%,$(LIB_OBJECTS)) \
                  $(OBJ_DIR)/image/system.o $(OBJ_DIR)/utils/process.o $(LDLIBS) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $^ -static -o $@.tmp
	mv -f $@.tmp $@

$(LIBRARY): $(LIB_OBJECTS) | $(LIB_DIR)
	$(RM) $@
	$(AR) rcs $@ $^

$(TEST_BINARY): $(TEST_OBJECTS) $(LIBRARY) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $^ $(LDFLAGS) $(LDLIBS) $(TEST_LDLIBS) -o $@

$(CLI_BINARY): $(CLI_OBJECTS) $(LIBRARY) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(COMPLETION_BINARY): $(COMPLETION_OBJECT) $(LIBRARY) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(BIN_DIR)/kez_print: $(SRC_DIR)/utils/colored_io.cpp | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MF $(BIN_DIR)/kez_print.d $< -o $@

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(OBJ_DIR)/tests/%.o: tests/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(LIB_DIR) $(BIN_DIR):
	mkdir -p $@

clean:
	rm -rf $(OBJ_DIR) $(LIB_DIR) $(LIBRARY) $(TEST_BINARY) $(CLI_BINARY) $(COMPLETION_BINARY) $(PRINT_BINARY)
	rm -rf $(BIN_DIR)

distclean: clean
	@echo "All build artifacts removed."

format:
	@pre-commit run --all-files 2>/dev/null || \
		clang-format -i --style=file $(shell find include src tests -name '*.hpp' -o -name '*.cpp')

-include $(LIB_OBJECTS:.o=.d) $(CLI_OBJECTS:.o=.d) $(COMPLETION_OBJECT:.o=.d) \
	$(TEST_OBJECTS:.o=.d) $(BIN_DIR)/kez_print.d $(OBJ_DIR)/runtime_main.d
