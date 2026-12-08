#include <memory>
#include <utility>

#include <benchmark/benchmark.h>

#include "liblesma/Backend/Codegen.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;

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
  // Codegen owns (and typechecking annotates) the AST, so every iteration gets a fresh parse,
  // made with the timer paused: the Codegen benchmarks measure typecheck + codegen as before.
  auto codegen(::benchmark::State& state) const -> std::unique_ptr<Codegen> {
    state.PauseTiming();
    auto parser = parse();
    state.ResumeTiming();

    Typechecker typechecker;
    typechecker.run(parser->getAst());
    auto takenTypeCache = typechecker.takeTypeCache();
    auto takenRootScope = typechecker.takeRootScope();
    auto codegen = std::make_unique<Codegen>(
        std::move(parser), srcMgr, __FILE__, std::vector<std::string>{}, true, true, "", nullptr,
        std::move(takenRootScope), std::move(takenTypeCache), typechecker.takeSpecializedTypeEnv(),
        typechecker.takeSpecializedTypeToTemplate(), typechecker.takeSpecializedClassTypes(),
        std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>{}, nullptr, false,
        false, false);
    codegen->run();
    return codegen;
  }

  auto compileAndRun(::benchmark::State& state) const -> void {
    for ([[maybe_unused]] auto _ : state) {
      auto cg = codegen(state);
      cg->prepareJit(cg->buildObjects(BuildProfile::Release, false));
      cg->executeJit();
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
    codegen(state)->optimize(BuildProfile::Release);
  }
}

// JIT and All measure the same thing; both names stay because recorded baselines carry them.
BENCHMARK_F(CodegenBenchmark, JIT)
(benchmark::State& state) { compileAndRun(state); }

BENCHMARK_F(CodegenBenchmark, All)
(benchmark::State& state) { compileAndRun(state); }
