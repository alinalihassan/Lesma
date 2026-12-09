#include <memory>
#include <utility>

#include <benchmark/benchmark.h>

#include <llvm/IR/LLVMContext.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/LlvmEmitter.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/IR/ArcLower.h"
#include "liblesma/IR/Effects.h"
#include "liblesma/IR/Lower.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;
using llvm::MemoryBuffer;
using llvm::SourceMgr;

// Each fixture adds the stage before the one it measures, so that stage's work is not timed.
class LexerBenchmark : public benchmark::Fixture {
protected:
  std::string source = "var y: int = 100\n"
                       "y = 101\n";
  std::shared_ptr<SourceMgr> srcMgr;

  void SetUp(const ::benchmark::State& /*state*/) override {
    srcMgr = std::make_shared<SourceMgr>();
    srcMgr->AddNewSourceBuffer(MemoryBuffer::getMemBuffer(source), llvm::SMLoc());
  }

  auto lex() const -> std::shared_ptr<Lexer> {
    auto lexer = std::make_shared<Lexer>(srcMgr);
    lexer->setSkipComments(true);
    lexer->scanAll();
    return lexer;
  }
};

class ParserBenchmark : public LexerBenchmark {
protected:
  std::shared_ptr<Lexer> lexer;

  void SetUp(const ::benchmark::State& state) override {
    LexerBenchmark::SetUp(state);
    lexer = lex();
  }

  auto parse() const -> std::unique_ptr<Parser> {
    auto parser = std::make_unique<Parser>(lexer->tokensView(), true);
    parser->parse();
    return parser;
  }
};

class CodegenBenchmark : public ParserBenchmark {
protected:
  struct CompiledModule {
    std::unique_ptr<llvm::LLVMContext> ctx;
    std::unique_ptr<llvm::TargetMachine> tm;
    std::unique_ptr<llvm::Module> mod;
  };

  auto codegen(::benchmark::State& state) const -> CompiledModule {
    state.PauseTiming();
    auto parser = parse();
    backend::initializeLlvmTargets();
    state.ResumeTiming();

    auto typechecker = std::make_shared<Typechecker>();
    typechecker->run(parser->getAst());
    AnalysisResult analysis;
    analysis.parser = std::move(parser);
    analysis.sourceMgr = srcMgr;
    analysis.mainFilePath = __FILE__;
    analysis.rootScope = typechecker->takeRootScope();
    analysis.typeCache = typechecker->takeTypeCache();
    analysis.specializedTypeEnv = typechecker->takeSpecializedTypeEnv();
    analysis.specializedTypeToTemplate = typechecker->takeSpecializedTypeToTemplate();
    analysis.specializedClassTypes = typechecker->takeSpecializedClassTypes();
    analysis.programImports =
        std::make_unique<ProgramImportRegistry>(typechecker->takeImportedModules());
    analysis.checker = std::move(typechecker);

    ir::Program prog = ir::lowerProgram(analysis);
    ir::findQuietFunctions(prog);
    ir::lowerArcProgram(prog);
    auto ctx = std::make_unique<llvm::LLVMContext>();
    auto tm = backend::createHostTargetMachine(llvm::CodeGenOptLevel::Aggressive);
    auto mod = backend::emitProgram(prog, *ctx, tm->createDataLayout(), tm->getTargetTriple());
    return CompiledModule{.ctx = std::move(ctx), .tm = std::move(tm), .mod = std::move(mod)};
  }

  auto compileAndRun(::benchmark::State& state) const -> void {
    for ([[maybe_unused]] auto _ : state) {
      auto cg = codegen(state);
      backend::runOptimizationPipeline(*cg.mod, *cg.tm, BuildProfile::Release);
      auto objects = backend::emitObjectBuffers(*cg.mod, *cg.tm, llvm::CodeGenOptLevel::Aggressive,
                                                /*allowSplit=*/true, __FILE__);
      backend::JitRunner runner;
      runner.prepare(cg.tm->createDataLayout(), cg.tm->getTargetTriple(), "main",
                     std::move(objects), {}, {});
      runner.execute(__FILE__);
    }
  }
};

BENCHMARK_F(LexerBenchmark, Lexer)
(benchmark::State& state) {
  for ([[maybe_unused]] auto _ : state) {
    lex();
  }
}

BENCHMARK_F(ParserBenchmark, Parser)
(benchmark::State& state) {
  for ([[maybe_unused]] auto _ : state) {
    parse();
  }
}

BENCHMARK_F(CodegenBenchmark, Initialize)
(benchmark::State& state) {
  for ([[maybe_unused]] auto _ : state) {
    codegen(state);
  }
}

BENCHMARK_F(CodegenBenchmark, Optimize)
(benchmark::State& state) {
  for ([[maybe_unused]] auto _ : state) {
    auto cg = codegen(state);
    backend::runOptimizationPipeline(*cg.mod, *cg.tm, BuildProfile::Release);
  }
}

// JIT and All measure the same thing; both names stay because recorded baselines carry them.
BENCHMARK_F(CodegenBenchmark, JIT)
(benchmark::State& state) { compileAndRun(state); }

BENCHMARK_F(CodegenBenchmark, All)
(benchmark::State& state) { compileAndRun(state); }
