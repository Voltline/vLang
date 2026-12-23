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
all: vlangc libvlangrt.a

# debug 目标，附加调试和地址消毒器选项
debug: CXXFLAGS += -g -fsanitize=address -fno-omit-frame-pointer
debug: vlangc

# test 目标
test: all
	./test.sh

# AST 拆分后的目标文件
AST_OBJS = codegen_utils.o ast_node.o ast_class.o ast_func.o ast_stmt.o ast_expr.o ast_string.o ast_reflect.o ast_spawn.o
AST_HEADERS = $(INCDIR)/ast.h $(INCDIR)/symbol.h $(INCDIR)/codegen_utils.h

# 链接
vlangc: lexer.o parser.o $(AST_OBJS) symbol.o semanticAnalysis.o errorReporter.o main.o
	$(CXX) $(CXXFLAGS) $(LLVM_LDFLAGS) $(LLVM_LIBS) -o vlangc lexer.o parser.o $(AST_OBJS) symbol.o semanticAnalysis.o errorReporter.o main.o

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
codegen_utils.o: $(SRCDIR)/codegen_utils.cpp $(AST_HEADERS)
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/codegen_utils.cpp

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

# 其他模块编译
symbol.o: $(SRCDIR)/symbol.cpp $(AST_HEADERS) $(INCDIR)/symbol.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/symbol.cpp

semanticAnalysis.o: $(SRCDIR)/semanticAnalysis.cpp $(AST_HEADERS) $(INCDIR)/semanticAnalysis.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/semanticAnalysis.cpp

errorReporter.o: $(SRCDIR)/errorReporter.cpp $(AST_HEADERS) $(INCDIR)/errorReporter.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/errorReporter.cpp

main.o: $(SRCDIR)/main.cpp $(AST_HEADERS) $(INCDIR)/os_module.h
	$(CXX) $(CXXFLAGS) -c $(SRCDIR)/main.cpp

# ===== 运行时库 =====
RUNTIME_DIR = runtime
RUNTIME_HEADERS = $(RUNTIME_DIR)/vlang_runtime.h $(RUNTIME_DIR)/vlang_container.h $(RUNTIME_DIR)/vlang_gc.h
CC := $(shell \
  if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then echo /opt/homebrew/opt/llvm/bin/clang; \
  elif command -v clang-18 >/dev/null 2>&1; then echo clang-18; \
  else echo clang; fi)

vlang_vector.o: $(RUNTIME_DIR)/vlang_vector.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_vector.c -I$(RUNTIME_DIR) -o vlang_vector.o

vlang_map.o: $(RUNTIME_DIR)/vlang_map.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_map.c -I$(RUNTIME_DIR) -o vlang_map.o

vlang_gc.o: $(RUNTIME_DIR)/vlang_gc.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_gc.c -I$(RUNTIME_DIR) -o vlang_gc.o

vlang_deque.o: $(RUNTIME_DIR)/vlang_deque.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_deque.c -I$(RUNTIME_DIR) -o vlang_deque.o

vlang_queue.o: $(RUNTIME_DIR)/vlang_queue.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_queue.c -I$(RUNTIME_DIR) -o vlang_queue.o

vlang_thread.o: $(RUNTIME_DIR)/vlang_thread.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_thread.c -I$(RUNTIME_DIR) -o vlang_thread.o -pthread

vlang_channel.o: $(RUNTIME_DIR)/vlang_channel.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_channel.c -I$(RUNTIME_DIR) -o vlang_channel.o -pthread

vlang_clock.o: $(RUNTIME_DIR)/vlang_clock.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_clock.c -I$(RUNTIME_DIR) -o vlang_clock.o

vlang_stdlib.o: $(RUNTIME_DIR)/vlang_stdlib.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_stdlib.c -I$(RUNTIME_DIR) -o vlang_stdlib.o

vlang_string.o: $(RUNTIME_DIR)/vlang_string.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_string.c -I$(RUNTIME_DIR) -o vlang_string.o

vlang_net.o: $(RUNTIME_DIR)/vlang_net.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_net.c -I$(RUNTIME_DIR) -o vlang_net.o

vlang_os.o: $(RUNTIME_DIR)/vlang_os.c $(RUNTIME_HEADERS)
	$(CC) -O2 -c $(RUNTIME_DIR)/vlang_os.c -I$(RUNTIME_DIR) -o vlang_os.o

libvlangrt.a: vlang_vector.o vlang_map.o vlang_gc.o vlang_deque.o vlang_queue.o vlang_thread.o vlang_channel.o vlang_clock.o vlang_stdlib.o vlang_string.o vlang_net.o vlang_os.o
	ar rcs libvlangrt.a vlang_vector.o vlang_map.o vlang_gc.o vlang_deque.o vlang_queue.o vlang_thread.o vlang_channel.o vlang_clock.o vlang_stdlib.o vlang_string.o vlang_net.o vlang_os.o

clean:
	rm -f *.o parser.tab.cpp parser.tab.hpp lexer.cpp compiler.out *.bc vlangc parser.output libvlangrt.a bench_gc

# ===== GC 基准测试 =====
BENCHDIR = bench

bench_gc: $(BENCHDIR)/bench_gc.c $(RUNTIME_DIR)/vlang_gc.c $(RUNTIME_DIR)/vlang_gc.h
	$(CC) -O2 -o bench_gc $(BENCHDIR)/bench_gc.c $(RUNTIME_DIR)/vlang_gc.c -I$(RUNTIME_DIR) -lm

bench: bench_gc
	./bench_gc

.PHONY: all clean debug test bench
