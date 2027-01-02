# 自动检测平台，配置 FLEX 和 BISON 路径
UNAME_S := $(shell uname -s)

ifeq ($(UNAME_S),Darwin)
  # macOS 使用 Homebrew 安装的 flex 和 bison
  BREW_PREFIX := $(shell brew --prefix)
  FLEX := $(BREW_PREFIX)/opt/flex/bin/flex
  BISON := $(BREW_PREFIX)/opt/bison/bin/bison
  FLEX_INCLUDE := $(BREW_PREFIX)/opt/flex/include
else
  # Linux 或其他系统直接用系统自带的
  FLEX := flex
  BISON := bison
  FLEX_INCLUDE := /usr/include
endif

# 自动检测 LLVM 工具链（优先 Homebrew LLVM，其次 llvm-config-18，最后系统默认）
LLVM_CONFIG ?= $(shell \
  if [ -x /opt/homebrew/opt/llvm/bin/llvm-config ]; then echo /opt/homebrew/opt/llvm/bin/llvm-config; \
  elif command -v llvm-config-18 >/dev/null 2>&1; then echo llvm-config-18; \
  else echo llvm-config; fi)
LLVM_CXXFLAGS_RAW = $(shell $(LLVM_CONFIG) --cxxflags)
LLVM_CXXFLAGS = $(filter-out -std=%,$(LLVM_CXXFLAGS_RAW))
LLVM_LDFLAGS = $(shell $(LLVM_CONFIG) --ldflags)
LLVM_LIBS = $(shell $(LLVM_CONFIG) --libs)

# 编译器
CXX := $(shell \
  if [ -x /opt/homebrew/opt/llvm/bin/clang++ ]; then echo /opt/homebrew/opt/llvm/bin/clang++; \
  elif command -v clang++-18 >/dev/null 2>&1; then echo clang++-18; \
  else echo clang++; fi)

# 目录结构
SRCDIR = src
INCDIR = include

# 基础编译选项（-Iinclude 查找头文件，-I. 查找生成的 parser.tab.hpp）
BASE_CXXFLAGS = -std=c++20 -Wall $(LLVM_CXXFLAGS) -I$(FLEX_INCLUDE) -I$(INCDIR) -I.

# 默认编译选项
CXXFLAGS ?= $(BASE_CXXFLAGS)

# 默认目标
all: vlangc vlangfmt libvlangrt.a libvlangrt-core.a

# debug 目标，附加调试和地址消毒器选项
debug: CXXFLAGS += -g -fsanitize=address -fno-omit-frame-pointer
debug: vlangc

# test 目标
test: all
	PATH="$(shell $(LLVM_CONFIG) --bindir):$$PATH" ./test.sh

# AST 拆分后的目标文件
AST_OBJS = codegen_utils.o debuginfo.o testrunner.o incremental.o lsp.o ast_node.o ast_class.o ast_func.o ast_stmt.o ast_expr.o ast_string.o ast_reflect.o ast_spawn.o simd.o arch_modules.o llvm_clone.o
# 每个目标都依赖全部头文件：结构体布局变化时必须全部重编（例如 SemanticAnalyzer 在 main.cpp 中构造）
AST_HEADERS = $(wildcard $(INCDIR)/*.h)

# 链接
# protoc 插件：protoc --plugin=protoc-gen-vlang=./protoc-gen-vlang --vlang_out=DIR x.proto
protoc-gen-vlang: tools/protoc-gen-vlang/main.vl vlangc libvlangrt.a
	./vlangc tools/protoc-gen-vlang/main.vl -o protoc-gen-vlang

vlangfmt: $(SRCDIR)/vlangfmt.cpp
	$(CXX) -std=c++20 -O2 -Wall -o vlangfmt $(SRCDIR)/vlangfmt.cpp

vlangc: lexer.o parser.o $(AST_OBJS) symbol.o semanticAnalysis.o errorReporter.o main.o
	$(CXX) $(CXXFLAGS) -o vlangc lexer.o parser.o $(AST_OBJS) symbol.o semanticAnalysis.o errorReporter.o main.o $(LLVM_LDFLAGS) $(LLVM_LIBS)

# Bison / Flex 生成规则（生成文件留在根目录）
parser.tab.cpp parser.tab.hpp: $(SRCDIR)/parser.y
	$(BISON) -d -t -v -o parser.tab.cpp $(SRCDIR)/parser.y

lexer.cpp: $(SRCDIR)/lexer.l parser.tab.hpp
	$(FLEX) --nounput -o lexer.cpp $(SRCDIR)/lexer.l

# 生成文件编译
lexer.o: lexer.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c lexer.cpp

parser.o: parser.tab.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c parser.tab.cpp -o parser.o

# AST 各模块编译
# 运行时函数的声明表由头文件生成，改动头文件后自动更新
$(SRCDIR)/runtime_decls.inc: runtime/vlang_abi.h runtime/vlang_runtime.h tools/gen_runtime_decls.py
	python3 tools/gen_runtime_decls.py runtime/vlang_abi.h runtime/vlang_runtime.h > $@

codegen_utils.o: $(SRCDIR)/codegen_utils.cpp $(SRCDIR)/runtime_decls.inc $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/codegen_utils.cpp

debuginfo.o: $(SRCDIR)/debuginfo.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/debuginfo.cpp

testrunner.o: $(SRCDIR)/testrunner.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/testrunner.cpp

incremental.o: $(SRCDIR)/incremental.cpp $(AST_HEADERS) include/incremental.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/incremental.cpp

lsp.o: $(SRCDIR)/lsp.cpp $(AST_HEADERS) include/lsp.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/lsp.cpp

ast_node.o: $(SRCDIR)/ast_node.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_node.cpp

ast_class.o: $(SRCDIR)/ast_class.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_class.cpp

ast_func.o: $(SRCDIR)/ast_func.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_func.cpp

ast_stmt.o: $(SRCDIR)/ast_stmt.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_stmt.cpp

ast_expr.o: $(SRCDIR)/ast_expr.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_expr.cpp

ast_string.o: $(SRCDIR)/ast_string.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_string.cpp

ast_reflect.o: $(SRCDIR)/ast_reflect.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_reflect.cpp

ast_spawn.o: $(SRCDIR)/ast_spawn.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/ast_spawn.cpp

simd.o: $(SRCDIR)/simd.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/simd.cpp

arch_modules.o: $(SRCDIR)/arch_modules.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/arch_modules.cpp

# 不带 RTTI：见文件开头
llvm_clone.o: $(SRCDIR)/llvm_clone.cpp
	$(CXX) $(CXXFLAGS) -fno-rtti -c $(SRCDIR)/llvm_clone.cpp

# 其他模块编译
symbol.o: $(SRCDIR)/symbol.cpp $(AST_HEADERS) $(INCDIR)/symbol.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/symbol.cpp

semanticAnalysis.o: $(SRCDIR)/semanticAnalysis.cpp $(AST_HEADERS) $(INCDIR)/semanticAnalysis.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/semanticAnalysis.cpp

errorReporter.o: $(SRCDIR)/errorReporter.cpp $(AST_HEADERS) $(INCDIR)/errorReporter.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/errorReporter.cpp

main.o: $(SRCDIR)/main.cpp $(AST_HEADERS) $(INCDIR)/os_module.h $(INCDIR)/net_modules.h $(INCDIR)/protobuf_module.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/main.cpp

# ===== 运行时库 =====
# core：引用计数、字符串与容器，只依赖分配器接口与 mem* 函数；hosted：回收器、线程、channel、os、net
RUNTIME_DIR = runtime
RUNTIME_HEADERS = $(RUNTIME_DIR)/vlang_abi.h $(RUNTIME_DIR)/vlang_runtime.h $(RUNTIME_DIR)/vlang_rt.h
CC := $(shell \
  if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then echo /opt/homebrew/opt/llvm/bin/clang; \
  elif command -v clang-18 >/dev/null 2>&1; then echo clang-18; \
  else echo clang; fi)
RT_CFLAGS = -O2 -std=c11 -Wall -Wextra -I$(RUNTIME_DIR)
CORE_OBJS = vlang_rc.o vlang_string.o vlang_vector.o vlang_deque.o vlang_map.o
HOSTED_OBJS = vlang_cycles.o vlang_cpu.o vlang_fmt.o vlang_thread.o vlang_channel.o vlang_sync.o vlang_clock.o vlang_stdlib.o vlang_net.o vlang_os.o vlang_tls.o
# OpenSSL 3's headers for vlang_tls.o (the tls and http modules); without them TLS reports itself unavailable
OPENSSL_INC := $(firstword $(wildcard $(VLANG_OPENSSL_DIR)/include /opt/homebrew/opt/openssl@3/include /usr/local/opt/openssl@3/include))

$(CORE_OBJS): vlang_%.o: $(RUNTIME_DIR)/vlang_%.c $(RUNTIME_HEADERS)
	$(CC) $(RT_CFLAGS) -ffreestanding -c $< -o $@

$(HOSTED_OBJS): vlang_%.o: $(RUNTIME_DIR)/vlang_%.c $(RUNTIME_HEADERS)
	$(CC) $(RT_CFLAGS) -D_GNU_SOURCE -pthread $(if $(filter vlang_tls.o,$@),$(if $(OPENSSL_INC),-I$(OPENSSL_INC))) -c $< -o $@

libvlangrt-core.a: $(CORE_OBJS)
	ar rcs $@ $(CORE_OBJS)

libvlangrt.a: $(CORE_OBJS) $(HOSTED_OBJS)
	ar rcs $@ $(CORE_OBJS) $(HOSTED_OBJS)

rc_test: $(RUNTIME_DIR)/tests/rc_test.c libvlangrt.a
	$(CC) $(RT_CFLAGS) -o $@ $< libvlangrt.a -pthread

abi_layout_test: $(RUNTIME_DIR)/tests/abi_layout_test.c libvlangrt.a
	$(CC) $(RT_CFLAGS) -o $@ $< libvlangrt.a -pthread

rwlock_fair_test: $(RUNTIME_DIR)/tests/rwlock_fair_test.c libvlangrt.a
	$(CC) $(RT_CFLAGS) -o $@ $< libvlangrt.a -pthread

# 运行时的 C 测试：引用计数、weak、环回收，以及 ABI v1 的布局
stats_alloc_test: $(RUNTIME_DIR)/tests/stats_alloc_test.c libvlangrt.a
	$(CC) $(RT_CFLAGS) -o $@ $< libvlangrt.a -pthread

task_queue_test: $(RUNTIME_DIR)/tests/task_queue_test.c $(RUNTIME_DIR)/vlang_thread.c libvlangrt.a
	$(CC) $(RT_CFLAGS) -D_GNU_SOURCE -o $@ $< libvlangrt.a -pthread

runtime-test: rc_test abi_layout_test rwlock_fair_test stats_alloc_test task_queue_test
	./rc_test
	./abi_layout_test
	./rwlock_fair_test
	./stats_alloc_test
	./task_queue_test

clean:
	rm -f *.o parser.tab.cpp parser.tab.hpp lexer.cpp compiler.out *.bc vlangc vlangfmt parser.output libvlangrt.a libvlangrt-core.a protoc-gen-vlang rc_test abi_layout_test rwlock_fair_test stats_alloc_test task_queue_test

# ===== 内存模型基准（bench/*.vl） =====
bench: vlangc libvlangrt.a
	./bench/run.sh

.PHONY: all clean debug test bench runtime-test
