#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include <gtest/gtest.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/IrBackend.h"
#include "liblesma/Backend/LlvmEmitter.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Driver/ProjectManifest.h"
#include "liblesma/Formatter/SourceFormatter.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/IR/ArcLower.h"
#include "liblesma/IR/Effects.h"
#include "liblesma/IR/Lower.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeInterner.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;
using llvm::MemoryBuffer;
using llvm::SourceMgr;

namespace {
// The class most ARC tests allocate, without and with a getter.
std::string const BOX_CLASS = R"(class Box {
  var value: int

  func new(value: int) {
    self.value = value
  }
}

)";
std::string const BOX_WITH_GET = R"(class Box {
  var value: int

  func new(value: int) {
    self.value = value
  }

  func get() -> int {
    return self.value
  }
}

)";

auto initializeSrcMgr(const std::string& src) -> std::shared_ptr<SourceMgr> {
  auto sourceMgr = std::make_shared<SourceMgr>(SourceMgr());
  sourceMgr->AddNewSourceBuffer(MemoryBuffer::getMemBufferCopy(src), llvm::SMLoc());
  return sourceMgr;
}

auto lex(const std::string& src) -> std::unique_ptr<Lexer> {
  auto lexer = std::make_unique<Lexer>(initializeSrcMgr(src));
  lexer->scanAll();
  return lexer;
}

struct ParsedSource {
  std::shared_ptr<SourceMgr> srcMgr;
  std::unique_ptr<Parser> parser;

  [[nodiscard]] auto statements() const -> std::vector<Statement*> {
    return parser->getAst()->getChildren();
  }
  [[nodiscard]] auto statementText(size_t index) const -> std::string {
    return statements().at(index)->toString(srcMgr.get(), "", true);
  }
};

/** Lexes and parses \p src; \p withFileInfo gives the parser the buffer and a file name. */
auto parseSource(const std::string& src, bool withFileInfo = false) -> ParsedSource {
  auto srcMgr = initializeSrcMgr(src);
  Lexer lexer(srcMgr);
  lexer.scanAll();
  auto parser = withFileInfo ? std::make_unique<Parser>(lexer.getTokens(), nullptr, srcMgr,
                                                        srcMgr->getNumBuffers(), "test.les")
                             : std::make_unique<Parser>(lexer.getTokens());
  parser->parseWithTrivia();
  return {.srcMgr = std::move(srcMgr), .parser = std::move(parser)};
}

/** The printed AST of a source that is a single statement. */
auto onlyStatementText(const std::string& src) -> std::string {
  ParsedSource const parsed = parseSource(src);
  EXPECT_EQ(parsed.statements().size(), 1U);
  return parsed.statementText(0);
}

auto buildModuleTextFromAnalysis(const AnalysisResult& result, bool arcDebug = false,
                                 bool arcTrace = false) -> std::string {
  backend::initializeLlvmTargets();
  auto tm = backend::createHostTargetMachine(llvm::CodeGenOptLevel::None);
  ir::Program prog = ir::lowerProgram(result);
  ir::findQuietFunctions(prog);
  ir::lowerArcProgram(prog);
  llvm::LLVMContext ctx;
  ctx.setDiscardValueNames(false);
  auto mod = backend::emitProgram(prog, ctx, tm->createDataLayout(), tm->getTargetTriple(),
                                  backend::EmitOptions{.arcDebug = arcDebug, .arcTrace = arcTrace});
  std::string out;
  llvm::raw_string_ostream os(out);
  mod->print(os, nullptr);
  return out;
}

auto buildModuleText(const std::string& src, bool arcDebug = false) -> std::string {
  auto options = std::make_unique<Options>();
  options->sourceType = SourceType::STRING;
  options->source = src;
  options->implicitFilePath = __FILE__;
  options->suppressWarnings = true;
  AnalysisResult result = analyze(std::move(options));
  EXPECT_FALSE(result.hasErrors());
  return buildModuleTextFromAnalysis(result, arcDebug);
}

/** Compiles \p src and runs it in the JIT; returns its exit code. */
auto runSource(const std::string& src, BuildProfile profile = BuildProfile::Debug) -> int {
  auto options = std::make_unique<Options>();
  options->sourceType = SourceType::STRING;
  options->source = src;
  options->implicitFilePath = __FILE__;
  options->suppressWarnings = true;
  AnalysisResult result = analyze(std::move(options));
  EXPECT_FALSE(result.hasErrors());
  return backend::IrBackend::compileProgram(
      result, backend::IrCompileOptions{.buildProfile = profile, .jit = true});
}

auto analyzeWith(SourceType sourceType, const std::string& source, bool suppressWarnings)
    -> AnalysisResult {
  auto options = std::make_unique<Options>();
  options->sourceType = sourceType;
  options->source = source;
  if (sourceType == SourceType::STRING) {
    options->implicitFilePath = "analysis_index_test.les";
  }
  options->suppressWarnings = suppressWarnings;
  return analyze(std::move(options));
}

auto analyzeSource(const std::string& src, bool suppressWarnings = true) -> AnalysisResult {
  return analyzeWith(SourceType::STRING, src, suppressWarnings);
}

auto analyzeFile(const std::filesystem::path& path) -> AnalysisResult {
  return analyzeWith(SourceType::FILE, path.string(), true);
}

auto firstDiagnostic(const AnalysisResult& result) -> std::string {
  return result.diagnostics.empty() ? "unknown analysis error" : result.diagnostics.front().message;
}

auto expectAnalyzes(const std::string& src) -> void {
  AnalysisResult const result = analyzeSource(src);
  EXPECT_FALSE(result.hasErrors()) << firstDiagnostic(result);
}

/** The messages of \p result's diagnostics of one severity. */
auto messages(const AnalysisResult& result, AnalysisDiagnosticSeverity severity)
    -> std::vector<std::string> {
  std::vector<std::string> out;
  for (const AnalysisDiagnostic& d : result.diagnostics) {
    if (d.severity == severity) {
      out.push_back(d.message);
    }
  }
  return out;
}

auto countContaining(const std::vector<std::string>& texts, const std::string& needle) -> size_t {
  return static_cast<size_t>(std::ranges::count_if(
      texts, [&needle](const std::string& text) { return text.contains(needle); }));
}

auto expectContains(const std::string& text, std::initializer_list<const char*> needles) -> void {
  for (const char* needle : needles) {
    EXPECT_TRUE(text.contains(needle)) << "missing \"" << needle << "\" in:\n" << text;
  }
}

/** Formats \p source, failing the test (and returning "") when it does not parse. */
auto format(const std::string& source, int width = 100) -> std::string {
  auto formatted = formatSource(source, "format_test.les", width);
  EXPECT_TRUE(formatted.has_value()) << (formatted.has_value() ? "" : formatted.error().message);
  return formatted.value_or("");
}

/** Formats already formatted text again: the result must parse, and callers expect it unchanged. */
auto reformat(const std::string& formatted, int width = 100) -> std::string {
  auto reparsed = parseSourceForFormatting(formatted, "format_test.les");
  EXPECT_TRUE(reparsed.has_value()) << (reparsed.has_value() ? "" : reparsed.error().message);
  return reparsed.has_value() ? formatParsedFile(*reparsed, width) : "";
}

auto expectReparses(const std::string& formatted) -> void {
  auto reparsed = parseSourceForFormatting(formatted, "format_test.les");
  EXPECT_TRUE(reparsed.has_value()) << (reparsed.has_value() ? "" : reparsed.error().message);
}

auto readFile(const std::filesystem::path& path) -> std::string {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

auto writeScratchFile(const std::filesystem::path& path, const std::string& contents) -> void {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path) << contents;
}

auto recreateScratchDir(const std::string& name) -> std::filesystem::path {
  std::filesystem::path const dir = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir;
}

/** A program of tests/lesma/success. */
auto successTest(const std::string& name) -> std::filesystem::path {
  return std::filesystem::path(__FILE__).parent_path() / "lesma" / "success" / name;
}

auto runFileWithArcDebug(const std::filesystem::path& path, bool arcTrace = false)
    -> std::pair<int, std::string> {
  AnalysisResult result = analyzeFile(path);
  testing::internal::CaptureStdout();
  int const exitCode = backend::IrBackend::compileProgram(
      result, backend::IrCompileOptions{.buildProfile = BuildProfile::Debug,
                                        .jit = true,
                                        .emitArcDebug = true,
                                        .emitArcTrace = arcTrace});
  return {exitCode, testing::internal::GetCapturedStdout()};
}

/** Writes \p source to a scratch file and runs it with `--arc-debug`: it must exit 0 and leave no
 *  live object. */
auto runArcPatternReportsZero(const std::string& name, const std::string& source) -> void {
  std::filesystem::path const mainPath =
      recreateScratchDir("lesma_arc_pattern_" + name) / "main.les";
  writeScratchFile(mainPath, source);
  auto const [exitCode, output] = runFileWithArcDebug(mainPath);
  EXPECT_EQ(exitCode, 0) << name;
  EXPECT_TRUE(output.contains("[arc] live objects: 0")) << name << "\n" << output;
}

TEST(LexerTest, Tokens) {
  auto lexer = lex("var y: int = 100\ny = 101\n");
  auto actualTokens = lexer->getTokens();
  const char* bufStart = actualTokens.front()->getStart().getPointer();

  struct ExpectedToken {
    TokenType type;
    const char* lexeme;
    int start;
    int end;
  };
  std::vector<ExpectedToken> const expectedTokens = {
      {TokenType::VAR, "var", 0, 3},           {TokenType::IDENTIFIER, "y", 4, 5},
      {TokenType::COLON, ":", 5, 6},           {TokenType::INT_TYPE, "int", 7, 10},
      {TokenType::EQUAL, "=", 11, 12},         {TokenType::INTEGER, "100", 13, 16},
      {TokenType::NEWLINE, "NEWLINE", 16, 17}, {TokenType::IDENTIFIER, "y", 17, 18},
      {TokenType::EQUAL, "=", 19, 20},         {TokenType::INTEGER, "101", 21, 24},
      {TokenType::NEWLINE, "NEWLINE", 24, 25}, {TokenType::EOF_TOKEN, "EOF", 24, 25},
  };
  ASSERT_EQ(expectedTokens.size(), actualTokens.size());
  for (size_t i = 0; i < expectedTokens.size(); i++) {
    const ExpectedToken& expected = expectedTokens[i];
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    llvm::SMRange const span = {llvm::SMLoc::getFromPointer(bufStart + expected.start),
                                llvm::SMLoc::getFromPointer(bufStart + expected.end)};
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    EXPECT_EQ(Token(expected.type, expected.lexeme, span), *actualTokens[i]);
  }
}

TEST(ParserTest, AST) {
  ParsedSource const parsed = parseSource("var y: int = 100\ny = 101\n");
  EXPECT_EQ(parsed.statements().size(), 2);
  EXPECT_EQ(parsed.statementText(0), "└──VarDecl[Line(1-1):Col(1-17)]: y: int = 100\n");
  EXPECT_EQ(parsed.statementText(1), "└──Assignment[Line(2-2):Col(1-8)]: y EQUAL 101\n");
}

// We cannot return from top-level, and the exit function just exits the whole
// process including the test
TEST(CodegenTest, Run) {
  EXPECT_EQ(runSource("var y: int = 100\ny = 101\n", BuildProfile::Release), 0);
}

TEST(CodegenIRTests, BorrowedArcReturnEmitsRetain) {
  std::string const moduleText = buildModuleText(BOX_CLASS + R"(func echo(box: Box) -> Box {
  return box
}

let kept = Box(1)
let out = echo(kept)
exit(kept.value + out.value)
)");

  expectContains(moduleText, {"__lesma_arc_retain", "ret ptr"});
}

TEST(CodegenIRTests, ForInIteratorCleanupReleasesIteratorSlot) {
  std::string const moduleText = buildModuleText(BOX_CLASS + R"(class OnceIter impl Iterator<Box> {
  var current: Box?

  func new(value: Box?) {
    self.current = value
  }

  func next() -> Box? {
    let out = self.current
    self.current = null
    return out
  }
}

class Once impl Iterable<Box> {
  var current: Box?

  func new(value: Box?) {
    self.current = value
  }

  func iter() -> OnceIter {
    return OnceIter(self.current)
  }
}

for item in Once(Box(3)) {
  exit(item.value)
}
)");

  expectContains(moduleText, {"OnceIter::next", "__lesma_arc_release"});
}

TEST(CodegenIRTests, ListOverwriteAndPopEmitStableOwnershipBlocks) {
  std::string const moduleText = buildModuleText(BOX_CLASS + R"(var items: list<Box> = []
items.push(Box(1))
items[0] = Box(2)
let tail = items.pop()
if tail is not null {
  exit(tail.value)
}
)");

  expectContains(moduleText, {"list<Box>::pop", "list<Box>::__operator_subscript_set",
                              "__lesma_arc_release"});
}

TEST(CodegenIRTests, ClosureCaptureMaterializationBuildsArcEnvironment) {
  std::string const moduleText =
      buildModuleText(BOX_CLASS + R"(func make_reader(box: Box) -> func() -> int {
  return func() -> int {
    return box.value
  }
}

let reader = make_reader(Box(7))
exit(reader())
)");

  expectContains(moduleText, {"environment.payload", "__lesma_arc_destroy_env_", "%lesma.closure"});
}

TEST(CodegenIRTests, OptionalReplacementEmitsReleaseOfPreviousValue) {
  std::string const moduleText = buildModuleText(BOX_WITH_GET + R"(var current: Box? = Box(1)
current = Box(2)
if current is null {
  exit(1)
} else {
  exit(current.get())
}
)");

  expectContains(moduleText, {"__lesma_arc_release", "arc.destroy"});
}

TEST(CodegenIRTests, AnyBoxedEnumPayloadBuildsEnumArcHelpers) {
  std::string const moduleText = buildModuleText(BOX_CLASS + R"(enum MaybeBox {
  None
  Some(Box)
}

var payload: any = MaybeBox.Some(Box(1))
payload = 7
)");

  expectContains(moduleText, {"__lesma_arc_destroy_box_", "__lesma_arc_release_"});
}

TEST(CodegenIRTests, NullCoalesceManagedPayloadBuildsMergePhi) {
  std::string const moduleText =
      buildModuleText(BOX_WITH_GET + R"(func choose(left: Box?, fallback: Box) -> Box {
  return left ?? fallback
}

let chosen = choose(Box(1), Box(2))
exit(chosen.get())
)");

  expectContains(moduleText, {"if.then", "if.else", "__lesma_arc_retain"});
}

TEST(CodegenIRTests, UnionMethodDispatchManagedReturnBuildsPhi) {
  std::string const moduleText = buildModuleText(BOX_WITH_GET + R"(class BoxA {
  var value: int

  func new(value: int) {
    self.value = value
  }

  func make() -> Box {
    return Box(self.value)
  }
}

class BoxB {
  var value: int

  func new(value: int) {
    self.value = value
  }

  func make() -> Box {
    return Box(self.value + 10)
  }
}

func read(value: BoxA | BoxB) -> int {
  let made = value.make()
  return made.get()
}

exit(read(BoxA(4)))
)");

  expectContains(moduleText, {"switch.case", "BoxA::make", "BoxB::make"});
}

TEST(CodegenIRTests, MainModuleCleanupRunsBeforeArcReport) {
  std::string const moduleText = buildModuleText(BOX_WITH_GET + R"(export var current: Box? = Box(4)

let first = current
if first is null {
  exit(1)
} else {
  if first.get() != 4 {
    exit(2)
  }
}
)",
                                                 true);

  size_t const endReleasePos = moduleText.find("end.release:");
  size_t const releaseCallPos = moduleText.find("call void @__lesma_arc_release", endReleasePos);
  size_t const reportCallPos = moduleText.find("call i32 (ptr, ...) @printf", endReleasePos);
  ASSERT_NE(endReleasePos, std::string::npos);
  ASSERT_NE(releaseCallPos, std::string::npos);
  ASSERT_NE(reportCallPos, std::string::npos);
  EXPECT_LT(releaseCallPos, reportCallPos);
}

TEST(CodegenIRTests, ImportedModuleFinisRunBeforeMainCleanupAndReport) {
  std::filesystem::path const scratchDir =
      recreateScratchDir("lesma_arc_ir_imported_module_cleanup");
  std::filesystem::path const modulePath = scratchDir / "arc_mod.les";
  std::filesystem::path const mainPath = scratchDir / "main.les";
  writeScratchFile(modulePath, R"(export class Box {
  var value: int

  func new(value: int) {
    self.value = value
  }

  func get() -> int {
    return self.value
  }
}

export var current: Box? = Box(7)
)");
  writeScratchFile(mainPath, R"(import "arc_mod.les"

export var local: arc_mod.Box? = arc_mod.Box(2)

let first = arc_mod.current
if first is null {
  exit(1)
} else {
  if first.get() != 7 {
    exit(2)
  }
}
)");

  std::string const moduleText = buildModuleTextFromAnalysis(analyzeFile(mainPath), true);
  size_t const endReleasePos = moduleText.find("end.release:");
  size_t const localRelPos = moduleText.find("local", endReleasePos);
  size_t const currentRelPos = moduleText.find("current", endReleasePos);
  size_t const reportCallPos = moduleText.find("call i32 (ptr, ...) @printf", endReleasePos);
  ASSERT_NE(endReleasePos, std::string::npos);
  ASSERT_NE(localRelPos, std::string::npos);
  ASSERT_NE(currentRelPos, std::string::npos);
  ASSERT_NE(reportCallPos, std::string::npos);
  EXPECT_LT(localRelPos, reportCallPos);
  EXPECT_LT(currentRelPos, reportCallPos);
}

TEST(ArcDebugRuntimeTests, LocalTopLevelArcChurnReportsZero) {
  runArcPatternReportsZero("local_zero", BOX_WITH_GET + R"(var current: Box? = Box(1)
current = Box(2)
if current is null {
  exit(1)
} else {
  if current.get() != 2 {
    exit(2)
  }
}
)");
}

// Each program below exercises one owned-temporary pattern that used to leak once per execution;
// the loops make a leak show up as several live objects.
TEST(ArcDebugRuntimeTests, ClosuresInContainersAndPopReportZero) {
  // Closures in lists and dicts are their pairs (code and environment): pushed, replaced, popped
  // and iterated without leaking an environment; `pop` moves a str or object out of the list.
  runArcPatternReportsZero("closures_in_containers", R"(func makeAdder(n: int) -> func(int) -> int {
  return func(x: int) -> int => x + n
}

class P {
  var x: int

  func new(x: int) {
    self.x = x
  }
}

var adders: list<func(int) -> int> = []
adders.push(makeAdder(1))
adders.push(makeAdder(2))
var total = 0
for add in adders {
  total += add(1)
}
let last = adders.pop()
var ops: dict<str, func(int) -> int> = {}
ops["inc"] = makeAdder(1)
ops["inc"] = makeAdder(5)
let inc = ops["inc"]
var people: list<P> = [P(1)]
let person = people.pop()
var words: list<str> = ["a"]
let word = words.pop()
if total != 5 or inc(1) != 6 or (func(x: int) -> int => x * 2)(3) != 6 {
  exit(1)
}
)");
}

TEST(ArcDebugRuntimeTests, FieldOfTemporaryReleasesTheObject) {
  // `getUser().name` / `.age`: the object a call returns is released once its field is read.
  runArcPatternReportsZero("field_of_temporary", R"(class User {
  var name: str
  var age: int

  func new(name: str, age: int) {
    self.name = name
    self.age = age
  }
}

func getUser() -> User {
  return User("ann", 30)
}

var total = 0
var i = 0
while i < 3 {
  total += getUser().age
  let n = getUser().name
  total += n.len()
  print(getUser().name)
  i += 1
}
if total != 99 {
  exit(1)
}
)");
}

TEST(ArcDebugRuntimeTests, OwnedTemporaryPatternsReportZero) {
  std::string const prelude = R"(class P {
  var x: int

  func new(x: int) {
    self.x = x
  }
  func me() -> P {
    return P(self.x)
  }
  func get() -> int {
    return self.x
  }
  func take(o: P) -> int {
    return o.x
  }
  func operator +(o: P) -> P {
    return P(self.x + o.x)
  }
}
func either(v: P | str) -> int {
  return 1
}
func boxes() -> list<P> {
  return [P(1), P(2)]
}
func mk(v: int) -> P {
  return P(v)
}
func opt(k: int) -> str? {
  if k > 2 {
    return null
  }
  return "o"
}
func pair(k: int) -> (str, P) {
  return ("p", P(k))
}
func maybe(v: P?) -> int {
  return 1
}
func pu(k: int) -> P | str {
  if k > 2 {
    return "u" + "v"
  }
  return P(k)
}
enum Outcome<T, E> {
  Ok(T)
  Err(E)
}
func res(k: int) -> Outcome<str, int> {
  if k > 2 {
    return Ok("r" + "s")
  }
  return Err(k)
}
func find(t: int) -> int {
  for v in [P(1), P(2), P(3)] {
    if v.get() == t {
      return v.get()
    }
  }
  return 0
}
func captureLocal() -> int {
  let p = P(4)
  let f = func() -> int {
    return p.get()
  }
  return f()
}
func captureBinding(r: Outcome<P, str>) -> int {
  match r {
    Outcome.Ok(p) => {
      let f = func() -> int {
        return p.get()
      }
      return f()
    }
    Outcome.Err(_) => {
      return 0
    }
  }
}
func scan(n: int) -> int {
  var j = 0
  while j < n {
    let c = mk(j)
    if c.get() == 100 {
      return 1
    }
    if c.get() >= 0 {
      let d = mk(j + 1)
      j = d.get()
    }
  }
  return 0
}
class Named {
  var name: str

  func new(name: str) {
    self.name = name
  }
}
class Sub : Named {
  func new(name: str) {
    super.new(name + "!")
  }
}
let a = P(1)
let s0 = "ab"
var i: int = 0
while i < 5 {
)";
  std::vector<std::pair<std::string, std::string>> const bodies = {
      {"method_result_binding", "  let s = a.me()\n"},
      {"discarded_method_result", "  a.me()\n"},
      {"discarded_function_result", "  mk(3)\n"},
      {"loop_body_binding", "  let s = P(5)\n"},
      {"receiver_temporary", "  let n = a.me().get()\n"},
      {"argument_temporary", "  let n = a.take(P(3))\n"},
      {"chained_concat", "  let t = s0 + s0 + s0\n"},
      {"interpolation", "  let t = \"v${i}\"\n"},
      {"optional_binding", "  let o = opt(i)\n"},
      {"nil_coalescing", "  let o = opt(i) ?? \"z\"\n"},
      {"destructuring", "  let w, q = pair(i)\n"},
      {"temporary_iterable",
       "  for c in \"ab\" {\n    let b = c\n  }\n  for v in [1, 2] {\n    let u = v\n  }\n"},
      {"compound_assign_operator", "  var q = P(1)\n  q += P(2)\n"},
      {"temporary_list_receiver", "  let n = boxes().len()\n"},
      {"union_argument", "  let k = either(a)\n"},
      {"constructor_temporary_argument", "  let n = Named(\"x${i}\")\n"},
      {"super_constructor_temporary", "  let n = Sub(\"y\")\n"},
      {"class_reassignment", "  var r = Named(\"a\")\n  r = Named(\"b\")\n"},
      {"optional_parameter_temporary", "  let k = maybe(P(2))\n"},
      {"is_check_temporary", "  let k = pu(i) is str\n"},
      {"match_temporary_scrutinee",
       "  let k = match res(i) {\n    Outcome.Ok(_) => 1\n    Outcome.Err(_) => 2\n  }\n"},
      {"subscript_temporary", "  let n = boxes()[0].get()\n"},
      {"dict_literal_union_value", "  var d: dict<str, P | str> = {\"k\": a}\n"},
      {"early_return_loop_block_binding", "  let k = scan(3)\n"},
      {"early_return_temporary_iterable", "  let k = find(2)\n"},
      {"lambda_captures_class_local", "  let k = captureLocal()\n"},
      {"lambda_captures_match_binding", "  let k = captureBinding(Outcome<P, str>.Ok(P(i)))\n"},
  };
  for (const auto& [name, body] : bodies) {
    runArcPatternReportsZero(name, prelude + body + "  i += 1\n}\n");
  }
}

TEST(ArcDebugRuntimeTests, ClosureTemporariesPassedAsArgumentsReportZero) {
  runArcPatternReportsZero("closure_args", R"(func makeAdder(n: int) -> func(int) -> int {
  return func(x: int) => x + n
}

func callIt(f: func(int) -> int) -> int {
  return f(1)
}

class Pipe {
  var stage: func(int) -> int

  func new(stage: func(int) -> int) {
    self.stage = stage
  }

  func run(f: func(int) -> int) -> int {
    return f(2)
  }
}

if callIt(makeAdder(5)) != 6 {
  exit(1)
}
var p = Pipe(makeAdder(7))
if p.run(makeAdder(1)) != 3 {
  exit(2)
}
var i = 0
while i < 10 {
  p.stage = makeAdder(i)
  i = i + 1
}
)");
}

TEST(ArcDebugRuntimeTests, MixedTupleBorrowedAndOwnedArcElementsReportZero) {
  runArcPatternReportsZero("tuple_mixed_zero", BOX_WITH_GET + R"(let a = Box(1)
let pair: (Box, Box) = (a, Box(2))
if pair[0].get() != 1 {
  exit(1)
}
if pair[1].get() != 2 {
  exit(2)
}
)");
}

TEST(ArcDebugRuntimeTests, EnumPayloadOverwriteReleasesManagedPayloads) {
  runArcPatternReportsZero("enum_payload_zero", BOX_WITH_GET + R"(enum MaybeBox {
  None
  Some(Box)
}

var current: MaybeBox = MaybeBox.Some(Box(1))
current = MaybeBox.None
if match current {
  MaybeBox.None => true
  MaybeBox.Some(_) => false
} == false {
  exit(1)
}
)");
}

TEST(ArcDebugRuntimeTests, EnumMultiPayloadOverwriteReleasesManagedPayloads) {
  runArcPatternReportsZero("enum_multi_payload_zero", BOX_CLASS + R"(enum MaybePair {
  Empty
  Pair(Box, Box)
}

var current: MaybePair = MaybePair.Pair(Box(1), Box(2))
current = MaybePair.Empty
if match current {
  MaybePair.Empty => true
  MaybePair.Pair(_, _) => false
} == false {
  exit(1)
}
)");
}

TEST(ArcDebugRuntimeTests, TraitValueResultsAndArgumentsReportZero) {
  // A class instance returned as a trait value, used once (`make().area()`), and objects passed
  // to a method called through a trait value.
  runArcPatternReportsZero("trait_values", R"(trait Shape {
  func area(scale: Box) -> int
}
class Box {
  var v: int
}
class Square impl Shape {
  func area(scale: Box) -> int {
    return scale.v
  }
}
func make() -> Shape {
  return Square()
}
func maybe() -> Shape? {
  return Square()
}
print(make().area(Box(2)))
let kept: Shape = make()
print(kept.area(Box(3)))
let optional = maybe()
if optional is not null {
  print(optional.area(Box(4)))
}
)");
}

TEST(ArcDebugRuntimeTests, AnyBoxedEnumPayloadReportsZero) {
  runArcPatternReportsZero("any_boxed_enum_payload_zero", BOX_CLASS + R"(enum MaybeBox {
  None
  Some(Box)
}

var payload: any = MaybeBox.Some(Box(1))
payload = 7
if payload is not int or payload as int != 7 {
  exit(1)
}
)");
}

TEST(ArcDebugRuntimeTests, GenericEnumPayloadOverwriteReportsZero) {
  runArcPatternReportsZero("generic_enum_payload_zero", BOX_CLASS + R"(enum Outcome<T, E> {
  Ok(T)
  Err(E)
}

var current: Outcome<Box, int> = Outcome.Ok(Box(1))
current = Outcome.Err(2)
if match current {
  Outcome.Err(value) => value == 2
  Outcome.Ok(_) => false
} == false {
  exit(1)
}
)");
}

TEST(ArcDebugRuntimeTests, ImportedModuleGlobalsReportZeroAfterCleanup) {
  auto const [exitCode, output] = runFileWithArcDebug(successTest("arc_export_global_heap.les"));
  EXPECT_EQ(exitCode, 0);
  expectContains(output, {"[arc] live objects: 0"});
}

TEST(ArcDebugRuntimeTests, StaticArcRootsReportZeroAfterCleanup) {
  auto const [exitCode, output] =
      runFileWithArcDebug(successTest("static_field_callable_closure.les"));
  EXPECT_EQ(exitCode, 0);
  expectContains(output, {"[arc] live objects: 0"});
}

TEST(ArcDebugRuntimeTests, OwnedTemporariesAreReleasedReportZero) {
  // Narrowed union reads, generic method arguments, trait requirements, list.map results, tuple
  // reads, comparisons and variadic C arguments of temporaries (each leaked once per iteration).
  auto const [exitCode, output] =
      runFileWithArcDebug(successTest("arc_owned_temporaries_released.les"));
  EXPECT_EQ(exitCode, 0);
  expectContains(output, {"[arc] live objects: 0"});
}

TEST(ArcDebugRuntimeTests, JsonParseAndStringifyReportZero) {
  // `root["k"] is not str or root["k"] != ...` narrowed a +1 union read and dropped its reference.
  auto const [exitCode, output] = runFileWithArcDebug(successTest("json_parse_stringify.les"));
  EXPECT_EQ(exitCode, 0);
  expectContains(output, {"[arc] live objects: 0"});
}

TEST(ArcDebugRuntimeTests, ArcTracePrintsModuleRootNamesDuringCleanup) {
  auto const [exitCode, output] =
      runFileWithArcDebug(successTest("static_field_callable_closure.les"), true);
  EXPECT_EQ(exitCode, 0);
  expectContains(output, {"[arc] alloc", "[arc] release", "[arc] free", "[arc] live objects: 0"});
}

// ============================================================================
// Additional Lexer Tests
// ============================================================================

TEST(LexerTests, LexFloat) {
  auto lexer = lex("var x = 3.14\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 5);
  EXPECT_EQ(tokens[0]->type, TokenType::VAR);
  EXPECT_EQ(tokens[1]->type, TokenType::IDENTIFIER);
  EXPECT_EQ(tokens[2]->type, TokenType::EQUAL);
  EXPECT_EQ(tokens[3]->type, TokenType::DOUBLE);
  EXPECT_EQ(tokens[3]->lexeme, "3.14");
}

TEST(LexerTests, LexFloatExponent) {
  for (std::string const lit : {"1e-9", "2.5E+3", "6.02e23", "1e5"}) {
    auto lexer = lex("var x = " + lit + "\n");
    auto tokens = lexer->getTokens();

    ASSERT_GE(tokens.size(), 5) << lit;
    EXPECT_EQ(tokens[3]->type, TokenType::DOUBLE) << lit;
    EXPECT_EQ(tokens[3]->lexeme, lit);
    EXPECT_EQ(tokens[4]->type, TokenType::NEWLINE) << lit;
  }
}

TEST(LexerTests, LexHexDigitEIsNotExponent) {
  auto lexer = lex("var x = 0x1e5\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 5);
  EXPECT_EQ(tokens[3]->type, TokenType::INTEGER);
  EXPECT_EQ(tokens[3]->lexeme, "0x1e5");
}

TEST(LexerTests, LexDigitSeparators) {
  for (auto const& [lit, type, value] :
       std::initializer_list<std::tuple<std::string, TokenType, std::string>>{
           {"1_000_000", TokenType::INTEGER, "1000000"},
           {"0xFF_FF", TokenType::INTEGER, "0xFFFF"},
           {"0b1010_1010", TokenType::INTEGER, "0b10101010"},
           {"0o7_7", TokenType::INTEGER, "0o77"},
           {"1_000.5", TokenType::DOUBLE, "1000.5"},
           {"1_0.2_5e-1_0", TokenType::DOUBLE, "10.25e-10"}}) {
    auto lexer = lex("var x = " + lit + "\n");
    auto tokens = lexer->getTokens();

    ASSERT_GE(tokens.size(), 5) << lit;
    EXPECT_EQ(tokens[3]->type, type) << lit;
    EXPECT_EQ(tokens[3]->lexeme, value) << lit;
    EXPECT_EQ(tokens[4]->type, TokenType::NEWLINE) << lit;
  }
}

TEST(LexerTests, LexMisplacedDigitSeparatorIsAnError) {
  for (std::string const lit : {"1__000", "1000_", "0x_FF", "1_.5", "1._5", "1_e5", "1.5_"}) {
    EXPECT_THROW((void) lex("var x = " + lit + "\n"), LexerError) << lit;
  }
}

TEST(FormatterTests, FormatKeepsDeclarationsAsWritten) {
  std::string const src =
      "var a, b: int\n\nclass P {\n  var x, y: float\n  var m, n = (1, 2)\n}\n\n"
      "let f = func(x: int, y: int = 2) => x + y\n";
  EXPECT_EQ(format(src), src);
}

TEST(FormatterTests, FormatKeepsDigitSeparators) {
  EXPECT_EQ(format("let x = 1_000_000 + 0xFF_FF\nlet y = 1_000.5\n"),
            "let x = 1_000_000 + 0xFF_FF\nlet y = 1_000.5\n");
}

TEST(LexerTests, LexString) {
  auto lexer = lex("var s = \"hello\"\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 5);
  EXPECT_EQ(tokens[3]->type, TokenType::STRING);
  EXPECT_EQ(tokens[3]->lexeme, "hello");
}

TEST(LexerTests, InterpolatedStringStartsAtItsQuote) {
  // A plain string and an interpolated one both start at the opening quote: the expression's span
  // is where hints and diagnostics for it go (`print(text: "Hi, ${name}")`).
  struct Case {
    const char* source;
    TokenType type;
    const char* lexeme;
  };
  for (Case const& c : {Case{"f(\"hi\")\n", TokenType::STRING, "hi"},
                        Case{"f(\"hi ${x}!\")\n", TokenType::STRING_TEMPLATE_CHUNK, "hi "}}) {
    auto lexer = lex(c.source);
    auto tokens = lexer->getTokens();
    ASSERT_GE(tokens.size(), 3) << c.source;
    EXPECT_EQ(tokens[2]->type, c.type) << c.source;
    EXPECT_EQ(tokens[2]->lexeme, c.lexeme) << c.source;
    EXPECT_EQ(tokens[2]->getStart().getPointer() - tokens.front()->getStart().getPointer(), 2)
        << c.source;
  }
}

TEST(LexerTests, LexInteger) {
  auto lexer = lex("var x = 42\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 5);
  EXPECT_EQ(tokens[3]->type, TokenType::INTEGER);
  EXPECT_EQ(tokens[3]->lexeme, "42");
}

TEST(LexerTests, LexBoolean) {
  auto lexer = lex("var x = true\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 5);
  // 'true' is lexed as TRUE_ keyword, not BOOL literal
  EXPECT_EQ(tokens[3]->type, TokenType::TRUE_);
  EXPECT_EQ(tokens[3]->lexeme, "true");
}

TEST(LexerTests, LexLineComments) {
  auto lexer = lex("var x = 1 // trailing\n// leading\nvar y = 2\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 11);
  EXPECT_EQ(tokens[4]->type, TokenType::LINE_COMMENT);
  EXPECT_EQ(tokens[4]->lexeme, "// trailing");
  EXPECT_EQ(tokens[5]->type, TokenType::NEWLINE);
  EXPECT_EQ(tokens[6]->type, TokenType::LINE_COMMENT);
  EXPECT_EQ(tokens[6]->lexeme, "// leading");
}

TEST(LexerTests, LexBlockComments) {
  auto lexer = lex("var x = 1 /* block\n * comment\n */\nvar y = 2\n");
  auto tokens = lexer->getTokens();

  ASSERT_GE(tokens.size(), 10);
  EXPECT_EQ(tokens[4]->type, TokenType::BLOCK_COMMENT);
  EXPECT_EQ(tokens[4]->lexeme, "/* block\n * comment\n */");
}

TEST(LexerTests, LexArithmeticOperators) {
  auto lexer = lex("var x = 1 + 2\n");
  auto tokens = lexer->getTokens();

  EXPECT_EQ(tokens[4]->type, TokenType::PLUS);
}

TEST(LexerTests, LexComparisonOperators) {
  auto lexer = lex("var x = 1 == 2\n");
  auto tokens = lexer->getTokens();

  EXPECT_EQ(tokens[4]->type, TokenType::EQUAL_EQUAL);
}

// ============================================================================
// Additional Parser Tests
// ============================================================================

TEST(ParserTests, ParseBinaryOp) {
  // BinaryOp toString returns "left OP right", so check for the operator
  EXPECT_NE(onlyStatementText("var x = 1 + 2\n").find("PLUS"), std::string::npos);
}

TEST(ParserTests, ParseUnaryMinus) {
  // UnaryOp toString returns "OP expr", so check for MINUS
  EXPECT_NE(onlyStatementText("var x = -5\n").find("MINUS"), std::string::npos);
}

TEST(ParserTests, ParseVarDecl) {
  EXPECT_NE(onlyStatementText("var x: int = 10\n").find("VarDecl"), std::string::npos);
}

TEST(ParserTests, ParseLetDecl) {
  EXPECT_NE(onlyStatementText("let x = 10\n").find("VarDecl"), std::string::npos);
}

TEST(ParserTests, SplitsMultiNameDeclarationsWithoutValues) {
  // `var a, b: int` is one declaration per name, as are class fields declared together; a local
  // with a value stays one destructuring declaration.
  auto srcMgr = initializeSrcMgr("var a, b: int\nlet c, d = (1, 2)\nclass P {\n  var x, y: "
                                 "float\n  var m, n: (int, str) = (1, \"s\")\n}\n");
  Lexer lexer(srcMgr);
  lexer.scanAll();
  Parser parser(lexer.getTokens());
  parser.parse();
  std::vector<Statement*> const statements = parser.getAst()->getChildren();
  ASSERT_EQ(statements.size(), 4U);
  EXPECT_EQ(llvm::cast<VarDecl>(statements[1])->getIdentifier()->getValue(), "b");
  EXPECT_EQ(llvm::cast<VarDecl>(statements[1])->getType()->getName(), "int");
  EXPECT_EQ(llvm::cast<VarDecl>(statements[2])->getVarLiterals().size(), 2U);
  auto const* cls = llvm::dyn_cast<Class>(statements[3]);
  ASSERT_NE(cls, nullptr);
  std::vector<VarDecl*> const fields = cls->getFields();
  ASSERT_EQ(fields.size(), 4U);
  EXPECT_EQ(fields[1]->getIdentifier()->getValue(), "y");
  EXPECT_EQ(fields[1]->getType()->getName(), "float");
  EXPECT_EQ(fields[3]->getType()->getName(), "str");
  EXPECT_NE(fields[3]->getValue(), nullptr);
}

TEST(ParserTests, ParsesNewlineBeforeClosersWithoutTrailingComma) {
  // A newline after the last element, before the closing bracket, needs no trailing comma.
  for (std::string const src : {
           "let xs = [\n  1,\n  2\n]\n",
           "let d = {\n  \"a\": 1,\n  \"b\": 2\n}\n",
           "let t = (\n  1,\n  2\n)\n",
           "let g = (\n  1\n)\n",
           "let v = xs[\n  0\n]\n",
           "f(\n  1,\n  2\n)\n",
           "o.m(\n  1,\n  2\n)\n",
           "func f(\n  a: int,\n  b: int\n) -> int {\n  return a\n}\n",
           "func id<\n  T\n>(x: T) -> T {\n  return x\n}\n",
           "let q: dict<\n  str,\n  int\n> = {}\n",
           "let r: (\n  int,\n  str\n) = (1, \"x\")\n",
           "let h: func(\n  int,\n  int\n) -> int = g\n",
       }) {
    auto parsed = parseSourceForFormatting(src, "closer_newline_test.les");
    EXPECT_TRUE(parsed.has_value()) << src << (parsed.has_value() ? "" : parsed.error().message);
  }
}

TEST(ParserTests, UnsafeBlockIsAStatementOrAValue) {
  // `unsafe { ... }` is a block expression: a statement of its own (even when it assigns), a
  // value, and the value of an enclosing block when it ends one.
  ParsedSource const parsed = parseSource("unsafe { p.pointee = 7 }\n"
                                          "let v = unsafe { p[0] }\n"
                                          "unsafe {\n  let a = 1\n  unsafe { p[a] = 2 }\n}\n");
  auto children = parsed.statements();
  ASSERT_EQ(children.size(), 3);
  auto const* statement = llvm::dyn_cast<ExpressionStatement>(children[0]);
  ASSERT_NE(statement, nullptr);
  auto const* block = llvm::dyn_cast<BlockExpr>(statement->getExpression());
  ASSERT_NE(block, nullptr);
  EXPECT_TRUE(block->isUnsafe());
  EXPECT_NE(llvm::dyn_cast<Assignment>(block->getBody()->getChildren()[0]), nullptr);
  auto const* decl = llvm::dyn_cast<VarDecl>(children[1]);
  ASSERT_NE(decl, nullptr);
  auto const* value = llvm::dyn_cast<BlockExpr>(decl->getValue());
  ASSERT_NE(value, nullptr);
  EXPECT_TRUE(value->isUnsafe());
  EXPECT_NE(value->getTailExpr(), nullptr);
  auto const* outer =
      llvm::dyn_cast<BlockExpr>(llvm::cast<ExpressionStatement>(children[2])->getExpression());
  ASSERT_NE(outer, nullptr);
  auto const* inner = llvm::dyn_cast_if_present<BlockExpr>(outer->getTailExpr());
  ASSERT_NE(inner, nullptr);
  EXPECT_TRUE(inner->isUnsafe());
}

TEST(FormatterTests, FormatFilePreservesCommentsAndIsIdempotent) {
  std::filesystem::path const path =
      std::filesystem::temp_directory_path() / "lesma_fmt_preserves_comments.les";
  std::ofstream(path)
      << "var  x=1 // inline\n// leading\nfunc  add(a:int,b:int)->int{\nreturn a+b\n}\n";

  auto formatted = formatFile(path, 100);
  ASSERT_TRUE(formatted.has_value()) << formatted.error().message;
  std::string const expected = "var x = 1 // inline\n"
                               "\n"
                               "// leading\n"
                               "func add(a: int, b: int) -> int {\n"
                               "  return a + b\n"
                               "}\n";
  EXPECT_EQ(*formatted, expected);

  std::ofstream(path) << expected;
  auto formattedAgain = formatFile(path, 100);
  ASSERT_TRUE(formattedAgain.has_value()) << formattedAgain.error().message;
  EXPECT_EQ(*formattedAgain, expected);

  std::filesystem::remove(path);
}

TEST(FormatterTests, DriverFormatsDirectoriesRecursively) {
  std::filesystem::path const root =
      std::filesystem::temp_directory_path() / "lesma_fmt_recursive_dir";
  std::filesystem::path const nested = root / "nested";
  std::filesystem::create_directories(nested);

  std::filesystem::path const lesFile = nested / "sample.les";
  std::filesystem::path const ignoredFile = nested / "ignore.txt";
  std::ofstream(lesFile) << "let  y=2\n";
  std::ofstream(ignoredFile) << "unchanged";

  EXPECT_EQ(Driver::formatPaths({root}, 100), 0);

  EXPECT_EQ(readFile(lesFile), "let y = 2\n");
  EXPECT_TRUE(std::filesystem::exists(ignoredFile));

  std::filesystem::remove_all(root);
}

TEST(FormatterTests, DriverFormatsDirectoriesBestEffortWhenSomeFilesDoNotParse) {
  std::filesystem::path const root =
      std::filesystem::temp_directory_path() / "lesma_fmt_recursive_best_effort";
  std::filesystem::create_directories(root);

  std::filesystem::path const validFile = root / "valid.les";
  std::filesystem::path const invalidFile = root / "invalid.les";
  std::ofstream(validFile) << "let  y=2\n";
  std::ofstream(invalidFile) << "let broken = {\n";

  EXPECT_EQ(Driver::formatPaths({root}, 100), 0);

  EXPECT_EQ(readFile(validFile), "let y = 2\n");

  std::filesystem::remove_all(root);
}

TEST(FormatterTests, ParserAttachesStatementTriviaAndNormalizedBlankLines) {
  ParsedSource const parsed =
      parseSource("// file comment\nlet x = 1 // trailing\n\n// step\nlet y = 2\n", true);
  std::vector<Statement*> const children = parsed.statements();
  ASSERT_EQ(children.size(), 2U);

  EXPECT_EQ(children[0]->getLeadingComments().size(), 1U);
  EXPECT_EQ(children[0]->getLeadingComments()[0].text, "// file comment");
  ASSERT_TRUE(children[0]->getTrailingComment().has_value());
  EXPECT_EQ(children[0]->getTrailingComment()->text, "// trailing");

  EXPECT_EQ(children[1]->getExtraBlankLinesBefore(), 1U);
  ASSERT_EQ(children[1]->getLeadingComments().size(), 1U);
  EXPECT_EQ(children[1]->getLeadingComments()[0].text, "// step");
}

TEST(FormatterTests, FormatSourceNormalizesOptionalBlankLines) {
  EXPECT_EQ(format("func work() -> void {\nlet a = 1\n\n\nlet b = 2\n\n// step\nlet c = 3\n}\n"),
            "func work() {\n"
            "  let a = 1\n"
            "\n"
            "  let b = 2\n"
            "\n"
            "  // step\n"
            "  let c = 3\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceKeepsParenthesesOnRightOperands) {
  // `a - (b - c)` is not `a - b - c`: only the left spine of an operator chain is flattened.
  EXPECT_EQ(format("let a = 10 - (3 + 2 - 1)\nlet b = 8 / (4 / 2)\nlet c = 1 + 2 - 3\n"
                   "let d = \"x\" + (\"y\" + \"z\")\n"),
            "let a = 10 - (3 + 2 - 1)\n"
            "let b = 8 / (4 / 2)\n"
            "let c = 1 + 2 - 3\n"
            "let d = \"x\" + (\"y\" + \"z\")\n");
}

TEST(FormatterTests, FormatSourceKeepsParenthesesThatChangeMeaningOrReadAsChains) {
  // The fmtbug_orig.les cases plus operators whose parser level differs from a naive table:
  // `not` binds looser than `==`, `as` tighter than `**`.
  std::string const source = "print(a - (b - c))\n"
                             "print(flag != (b != 0))\n"
                             "print((a < b) == (b < c))\n"
                             "print((a == b) == false)\n"
                             "print((not flag) == false)\n"
                             "print(not (a == b))\n"
                             "print(not not flag)\n"
                             "print((f ** 2.0) as int)\n"
                             "print(2.0 ** (3.0 ** 2.0))\n";
  EXPECT_EQ(format(source), source);
}

/** The syntax tree of \p source as text, without source positions: equal for two sources exactly
 *  when they parse to the same tree. Empty when \p source does not parse. */
auto syntaxTreeWithoutPositions(const std::string& source) -> std::string {
  auto parsed = parseSourceForFormatting(source, "format_test.les");
  if (!parsed.has_value()) {
    return "";
  }
  std::string const tree = parsed->parser->getAst()->toString(parsed->sourceMgr.get(), "", true);
  static std::regex const POSITION(R"(\[Line\([0-9-]+\):Col\([0-9-]+\)\])");
  return std::regex_replace(tree, POSITION, "");
}

TEST(FormatterTests, FormattingKeepsTheSyntaxTreeOfEveryProgram) {
  // Every test program and the stdlib, at the default width and at a narrow one (which breaks
  // lines inside expressions): formatting may change layout and parentheses, never the tree.
  std::filesystem::path const repo = std::filesystem::path(__FILE__).parent_path().parent_path();
  size_t checked = 0;
  for (std::filesystem::path const& dir :
       {repo / "tests" / "lesma", repo / "src" / "stdlib", repo / "benchmark" / "programs"}) {
    if (!std::filesystem::exists(dir)) {
      continue;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
      if (entry.path().extension() != ".les") {
        continue;
      }
      std::string const source = readFile(entry.path());
      std::string const tree = syntaxTreeWithoutPositions(source);
      if (tree.empty()) {
        continue; // a failure test that does not parse
      }
      for (int const width : {100, 30}) {
        auto formatted = formatSource(source, entry.path().string(), width);
        ASSERT_TRUE(formatted.has_value()) << entry.path() << ": " << formatted.error().message;
        // Reported without the trees, which are long: `lesma fmt` and `lesma run -d ast` show them.
        EXPECT_TRUE(syntaxTreeWithoutPositions(*formatted) == tree)
            << entry.path().string() << " parses differently once formatted at width " << width;
      }
      ++checked;
    }
  }
  EXPECT_GT(checked, 300U);
}

TEST(FormatterTests, FormatSourceKeepsParenthesesTheParserNeeds) {
  // Operators the type after `as` / `is` would take (`|` makes a union, `<` starts type
  // arguments), a right-associative `??`, and parentheses kept for readers (casts and prefix
  // operators under `**`); every other pair is dropped.
  std::string const source = "print((x as int) | 1)\n"
                             "print((x as Box) < y)\n"
                             "print(1 + (x as int) | 2)\n"
                             "print((a ?? b) ?? c)\n"
                             "print(a ?? b ?? c)\n"
                             "print((n as int) % 3)\n"
                             "print(1 + (n as int))\n"
                             "print((-2) ** 2)\n"
                             "print(2 ** -2)\n"
                             "print((x is int) == true)\n";
  EXPECT_EQ(format(source), source);
  EXPECT_EQ(
      format("print((-x) as int)\nprint(-(x as int))\nprint((a.b)[0])\nprint((await t) + 1)\n"),
      "print(-x as int)\nprint(-(x as int))\nprint(a.b[0])\nprint(await t + 1)\n");
  // A cast written without parentheses gets none: formatting is stable on such code.
  std::string const bare = "print(n as int % 3)\n"
                           "print(p as int == 0)\n"
                           "print(1 + n as int)\n";
  EXPECT_EQ(format(bare), bare);
}

TEST(FormatterTests, FormatSourceKeepsAssignmentTargetOnOneLine) {
  // A long list assigned to a member breaks inside the brackets, never inside `self.h`
  // (`self\n.h = [` does not parse); a typed `let` keeps its type on one line too.
  std::string const source =
      "class H {\n"
      "  var h: list<uint32>\n"
      "\n"
      "  func new() {\n"
      "    self.h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c]\n"
      "  }\n"
      "}\n"
      "\n"
      "let k: list<uint32> = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f]\n";
  std::string const formatted = format(source, 60);
  EXPECT_NE(formatted.find("    self.h = [\n      0x6a09e667,\n"), std::string::npos) << formatted;
  EXPECT_NE(formatted.find("let k: list<uint32> = [\n  0x6a09e667,\n"), std::string::npos)
      << formatted;

  EXPECT_EQ(reformat(formatted, 60), formatted);
}

TEST(FormatterTests, FormatSourceKeepsDestructuringOnOneLine) {
  EXPECT_EQ(format("let x, y = pair()\nfunc f() {\nvar first, second, third = triple()\n}\n"),
            "let x, y = pair()\n"
            "\n"
            "func f() {\n"
            "  var first, second, third = triple()\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceKeepsBlankLineAfterHeaderComment) {
  std::string const source = "// Header comment.\n// Second line.\n\nimport os\n\nlet x = 1\n";
  EXPECT_EQ(format(source), source);

  // A comment directly above its statement stays attached.
  std::string const attached = format("// about x\nlet x = 1\n");
  EXPECT_EQ(attached, "// about x\nlet x = 1\n");
}

TEST(FormatterTests, FormatSourceKeepsCommentAfterImports) {
  EXPECT_EQ(format("import os\nfrom time import sleep\n\n// keep me\nlet x = 1\n"),
            "import os\nfrom time import sleep\n\n// keep me\nlet x = 1\n");
}

TEST(FormatterTests, FormatSourceKeepsCallsOfExpressions) {
  // A called lambda keeps its parentheses; calls of call results and elements stay as written.
  std::string const source = "let v = (func() -> int => 41)()\n"
                             "let w = makeAdder(1)(2)\n"
                             "let h = handlers[1](5, 6)\n";
  EXPECT_EQ(format(source), source);
}

TEST(FormatterTests, FormatSourcePreservesEnumValueComments) {
  EXPECT_EQ(format("enum Status {\nREADY\n\n// transitional\nWAITING // trailing\n}\n"),
            "enum Status {\n"
            "  READY\n"
            "\n"
            "  // transitional\n"
            "  WAITING // trailing\n"
            "}\n");
}

TEST(FormatterTests, FormatSourcePreservesBlockComments) {
  EXPECT_EQ(format("func work() -> void {\n/* setup\n * step\n */\nlet x = 1\n}\n"),
            "func work() {\n"
            "  /* setup\n"
            "   * step\n"
            "   */\n"
            "  let x = 1\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceNormalizesDocComments) {
  EXPECT_EQ(format("/**\n* summary\n*details\n*/\nfunc work() -> int { return 1 }\n"),
            "/**\n"
            " * summary\n"
            " * details\n"
            " */\n"
            "func work() -> int {\n"
            "  return 1\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceKeepsTextBeforeDocCommentEnd) {
  EXPECT_EQ(format("/** First line\n *  second line. */\nfunc work() -> int { return 1 }\n"),
            "/** First line\n"
            " *  second line.\n"
            " */\n"
            "func work() -> int {\n"
            "  return 1\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceIsParseStable) {
  std::string const formatted =
      format("// heading\nfunc add(a:int,b:int)->int{\nreturn a+b\n}\n\nlet result=add(1,2)\n");
  EXPECT_EQ(reformat(formatted), formatted);
}

TEST(FormatterTests, FormatSourceCanonicalizesOptionalTypeSyntax) {
  EXPECT_EQ(format("let value: int | null = null\n"), "let value: int? = null\n");
}

TEST(FormatterTests, FormatSourcePreservesNilCoalescingPrecedence) {
  EXPECT_EQ(format("let ok = maybe ?? 0 == 1\n"), "let ok = maybe ?? 0 == 1\n");
}

TEST(FormatterTests, FormatSourcePreservesNullCoalescingAssignment) {
  EXPECT_EQ(format("var maybe: int? = null\nmaybe ?"
                   "?= 1\n"),
            "var maybe: int? = null\nmaybe ?"
            "?= 1\n");
}

TEST(FormatterTests, FormatSourcePreservesAddressOfUnaryOperator) {
  std::string const formatted = format("var x = 1\nlet p: Pointer<int> = unsafe { &x }\n");
  EXPECT_NE(formatted.find("&x"), std::string::npos);
  EXPECT_EQ(formatted.find("?x"), std::string::npos);
}

TEST(FormatterTests, FormatSourcePreservesBitwisePipeOperator) {
  std::string const formatted =
      format("func combine(lhs: int, rhs: int) -> int {\nreturn lhs | rhs\n}\n");
  EXPECT_NE(formatted.find("lhs | rhs"), std::string::npos);
  EXPECT_EQ(formatted.find("lhs ? rhs"), std::string::npos);
}

TEST(FormatterTests, FormatSourcePreservesParensForCastBeforeDotAccess) {
  std::string const formatted = format("func readValue(boxed: any) -> int {\n"
                                       "return (boxed as Box).value\n"
                                       "}\n");
  EXPECT_NE(formatted.find("(boxed as Box).value"), std::string::npos);
}

TEST(FormatterTests, FormatSourcePreservesInferredExpressionLambdaReturnType) {
  std::string const formatted = format("let inc = func(x: int) => x + 1\n");
  EXPECT_NE(formatted.find("func(x: int) => x + 1"), std::string::npos);
  EXPECT_EQ(formatted.find("-> void"), std::string::npos);
}

TEST(FormatterTests, FormatSourceOmitsExplicitVoidReturnTypesEverywhere) {
  std::string const formatted =
      format("func work() -> void {\n"
             "  pass\n"
             "}\n"
             "func takes(callback: func(int) -> void) -> void {\n"
             "  callback(1)\n"
             "}\n"
             "let handler: func(int) -> void = func(value: int) -> void {\n"
             "  pass\n"
             "}\n");
  EXPECT_EQ(formatted.find("-> void"), std::string::npos);
}

TEST(FormatterTests, NarrowWidthBreaksLongCalls) {
  EXPECT_EQ(format("combine(alpha, beta, gamma, delta)\n", 20), "combine(\n"
                                                                "  alpha,\n"
                                                                "  beta,\n"
                                                                "  gamma,\n"
                                                                "  delta,\n"
                                                                ")\n");
}

TEST(FormatterTests, NarrowWidthBreaksChainedCallsOneSegmentPerLine) {
  std::string const formatted =
      format("let total = xs.map(func(x: int) => x + 1).filter(func(x: int) => "
             "x > 5).reduce(func(acc: int, x: int) => acc + x, 0)\n",
             32);
  EXPECT_EQ(formatted, "let total = xs\n"
                       "  .map(func(x: int) => x + 1)\n"
                       "  .filter(func(x: int) => x > 5)\n"
                       "  .reduce(\n"
                       "    func(\n"
                       "      acc: int,\n"
                       "      x: int,\n"
                       "    ) => acc + x,\n"
                       "    0,\n"
                       "  )\n");
  expectReparses(formatted);
}

TEST(FormatterTests, TopLevelMajorDeclarationsCapAtOneBlankLine) {
  EXPECT_EQ(format("func a() -> void {}\n\n\nfunc b() -> void {}\n"), "func a() {}\n"
                                                                      "\n"
                                                                      "func b() {}\n");
}

TEST(FormatterTests, NarrowWidthBreaksLongReturnExpressionAndReparses) {
  std::string const formatted =
      format("func check(b: uint8) -> bool {\nreturn b == 9 as uint8 or b == 32 as uint8\n}\n", 20);
  EXPECT_TRUE(formatted.find("return\n") == std::string::npos);
  EXPECT_TRUE(formatted.find("return b == 9 as uint8 or b == 32 as uint8") == std::string::npos);
  expectReparses(formatted);
}

TEST(FormatterTests, NarrowWidthWrapsRepeatedBinaryOperatorsConsistently) {
  EXPECT_EQ(format("func calc() -> int {\nreturn alpha + beta + gamma + delta\n}\n", 22),
            "func calc() -> int {\n"
            "  return alpha\n"
            "    + beta\n"
            "    + gamma\n"
            "    + delta\n"
            "}\n");
}

TEST(FormatterTests, NarrowWidthBreaksLongIfConditionAndReparses) {
  std::string const formatted =
      format("func check(flag: bool, other: bool, extra: bool) -> bool {\nif "
             "flag and other or extra { return true }\nreturn false\n}\n",
             24);
  EXPECT_TRUE(formatted.find("flag and other or extra") == std::string::npos);
  expectReparses(formatted);
}

TEST(FormatterTests, NarrowWidthBreaksLongAssignmentAndReparses) {
  std::string const formatted =
      format("func work() -> void {\nvalue = alpha + beta + gamma + delta\n}\n", 20);
  EXPECT_TRUE(formatted.find("value = alpha + beta + gamma + delta") == std::string::npos);
  expectReparses(formatted);
}

TEST(FormatterTests, NarrowWidthBreaksLongWhileConditionAndReparses) {
  std::string const formatted =
      format("func work() -> void {\nwhile alpha and beta or gamma { break }\n}\n", 20);
  EXPECT_TRUE(formatted.find("while alpha and beta or gamma") == std::string::npos);
  expectReparses(formatted);
}

TEST(FormatterTests, NarrowWidthBreaksLongLambdaExpressionBodyAndReparses) {
  std::string const formatted = format(
      "func work() -> void {\nlet f = func(x: int) -> int => alpha + beta + gamma + delta\n}\n",
      24);
  EXPECT_TRUE(formatted.find("=> alpha + beta + gamma + delta") == std::string::npos);
  expectReparses(formatted);
}

TEST(FormatterTests, FormatSourceParsesIndentedContinuationInput) {
  std::string const formatted =
      format("func check(b: uint8) -> bool {\n"
             "  return\n"
             "    b == 9 as uint8 or b == 10 as uint8 or b == 11 as uint8 or b "
             "== 12 as uint8 or b == 13 as uint8\n"
             "      or b == 32 as uint8\n"
             "}\n");
  expectReparses(formatted);
}

TEST(FormatterTests, FormatSourcePreservesLogicalSectionsInsideBlocks) {
  EXPECT_EQ(format("func work() -> void {\n"
                   "let a = 1\n"
                   "\n"
                   "// phase two\n"
                   "let b = 2\n"
                   "\n"
                   "let c = 3\n"
                   "}\n"),
            "func work() {\n"
            "  let a = 1\n"
            "\n"
            "  // phase two\n"
            "  let b = 2\n"
            "\n"
            "  let c = 3\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceWrapsClassHeadsAndSeparatesFieldsFromMethods) {
  EXPECT_EQ(format("class Widget : Base impl FirstTrait, SecondTrait, ThirdTrait {\n"
                   "var value: int\n"
                   "func read() -> int { return self.value }\n"
                   "}\n",
                   36),
            "class Widget : Base\n"
            "  impl FirstTrait,\n"
            "  SecondTrait,\n"
            "  ThirdTrait {\n"
            "  var value: int\n"
            "\n"
            "  func read() -> int {\n"
            "    return self.value\n"
            "  }\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceKeepsNamedImportsOnOneLine) {
  EXPECT_EQ(format("from json import Json, JsonErr, Serializable\n", 20),
            "from json import Json, JsonErr, Serializable\n");
}

TEST(FormatterTests, FormatSourceKeepsBlankLineAfterImports) {
  EXPECT_EQ(format("from json import Json, JsonErr, Serializable\n"
                   "class User {\n"
                   "var name: str\n"
                   "}\n"),
            "from json import Json, JsonErr, Serializable\n"
            "\n"
            "class User {\n"
            "  var name: str\n"
            "}\n");
}

TEST(FormatterTests, FormatSourceKeepsBlankLineAfterImportsBeforeLet) {
  EXPECT_EQ(format("from \"type_alias_export_mod.les\" import MaybeNum, Word\n"
                   "let maybe: MaybeNum = null\n"),
            "from \"type_alias_export_mod.les\" import MaybeNum, Word\n"
            "\n"
            "let maybe: MaybeNum = null\n");
}

TEST(FormatterTests, FormatSourceSupportsValuePositionTypeReceivers) {
  EXPECT_EQ(format("func wrap() -> Outcome<int, int> {\nreturn Outcome<int, int>.Ok(1)\n}\n"),
            "func wrap() -> Outcome<int, int> {\n"
            "  return Outcome<int, int>.Ok(1)\n"
            "}\n");
}

TEST(TypecheckTests, SubstitutedUnionsAreNamedByTheirTypeArguments) {
  // `dict<K, V>.get` returns `V?`: on a `dict<str, int>` that is an `int | null`, in messages too.
  AnalysisResult const result = analyzeSource("let d = {\"a\": 1}\nlet g: str = d.get(\"a\")\n");
  ASSERT_TRUE(result.hasErrors());
  std::string const message = firstDiagnostic(result);
  EXPECT_NE(message.find("int | null"), std::string::npos) << message;
  EXPECT_EQ(message.find("V | null"), std::string::npos) << message;
}

TEST(TypecheckTests, TopLevelCodeUsesLaterFunctionsAndClasses) {
  // Analysis records errors and continues: a statement retried after the declarations must not
  // leave a stale error from its first attempt.
  AnalysisResult const ok = analyzeSource("let t = make()\n"
                                          "let b = Box(t)\n"
                                          "let f = func() -> int => make()\n"
                                          "print(b.v + f())\n"
                                          "func make() -> int {\n  return 4\n}\n"
                                          "class Box {\n  let v: int\n"
                                          "  func new(v: int) {\n    self.v = v\n  }\n}\n");
  EXPECT_FALSE(ok.hasErrors()) << firstDiagnostic(ok);

  AnalysisResult const bad = analyzeSource("let t = nowhere()\nfunc make() -> int {\n"
                                           "  return 4\n}\n");
  ASSERT_TRUE(bad.hasErrors());
  std::vector<std::string> const errors = messages(bad, AnalysisDiagnosticSeverity::Error);
  EXPECT_EQ(errors.size(), 1U);
  EXPECT_EQ(countContaining(errors, "nowhere"), errors.size()) << firstDiagnostic(bad);
}

TEST(ParserTests, ReturnExpressionAllowsIndentedContinuation) {
  expectAnalyzes("func check(b: uint8) -> bool {\n"
                 "  return\n"
                 "    b == 9 as uint8 or b == 10 as uint8 or b == 11 "
                 "as uint8 or b == 12 as uint8 or b == 13 as uint8\n"
                 "      or b == 32 as uint8\n"
                 "}\n");
}

TEST(ParserTests, LogicalExpressionAllowsIndentedContinuationInInitializer) {
  expectAnalyzes("func check() -> bool {\n"
                 "  let result = true and\n"
                 "    false or\n"
                 "    true\n"
                 "  return result\n"
                 "}\n");
}

TEST(ParserTests, ArithmeticExpressionAllowsIndentedContinuation) {
  expectAnalyzes("func calc() -> int {\n"
                 "  return 1 +\n"
                 "    2 * 3 -\n"
                 "    4\n"
                 "}\n");
}

TEST(ParserTests, ComparisonOperatorsAllowIndentedContinuationBeforeOperator) {
  expectAnalyzes("func check(b: uint8) -> bool {\n"
                 "  return b\n"
                 "    == 9 as uint8\n"
                 "    or b\n"
                 "      == 32 as uint8\n"
                 "}\n");
}

TEST(ParserTests, ContinuationExpressionDoesNotConsumeFollowingStatement) {
  expectAnalyzes("func calc() -> int {\n"
                 "  let total = 1 +\n"
                 "    2\n"
                 "  let extra = 3\n"
                 "  return total + extra\n"
                 "}\n");
}

TEST(ParserTests, InitializerAllowsIndentedContinuationAfterEquals) {
  expectAnalyzes("func calc() -> int {\n"
                 "  let total =\n"
                 "    1 + 2\n"
                 "  return total\n"
                 "}\n");
}

TEST(ParserTests, UnaryOperatorAllowsIndentedContinuationAfterOperator) {
  expectAnalyzes("func check(flag: bool) -> bool {\n"
                 "  return not\n"
                 "    flag\n"
                 "}\n");
}

TEST(ParserTests, IfConditionAllowsIndentedContinuationAfterKeyword) {
  expectAnalyzes("func check(a: bool, b: bool) -> bool {\n"
                 "  if\n"
                 "    a or b {\n"
                 "    return true\n"
                 "  }\n"
                 "  return false\n"
                 "}\n");
}

TEST(ParserTests, WhileConditionAllowsIndentedContinuationAfterKeyword) {
  expectAnalyzes("func spin(a: bool, b: bool) -> void {\n"
                 "  while\n"
                 "    a and b {\n"
                 "    break\n"
                 "  }\n"
                 "}\n");
}

TEST(ParserTests, ForIterableAllowsIndentedContinuationAfterIn) {
  expectAnalyzes("func walk() -> void {\n"
                 "  for item in\n"
                 "    range(3) {\n"
                 "    print(item)\n"
                 "  }\n"
                 "}\n");
}

TEST(ParserTests, ParameterDefaultAllowsIndentedContinuationAfterEquals) {
  expectAnalyzes("func check(flag: bool =\n"
                 "  true or false) -> bool {\n"
                 "  return flag\n"
                 "}\n");
}

TEST(ParserTests, LambdaExpressionBodyAllowsIndentedContinuationAfterFatArrow) {
  expectAnalyzes("func check() -> int {\n"
                 "  let f = func(x: int) -> int =>\n"
                 "    x + 1\n"
                 "  return f(1)\n"
                 "}\n");
}

// ============================================================================
// Additional Codegen Tests
// ============================================================================

TEST(CodegenTests, Arithmetic) { EXPECT_EQ(runSource("var x = 2 + 3 * 4\n"), 0); }

TEST(CodegenTests, FloatLiteral) { EXPECT_EQ(runSource("var x: float = 3.14\n"), 0); }

TEST(CodegenTests, StringLiteral) { EXPECT_EQ(runSource("var s = \"hello\"\n"), 0); }

TEST(CodegenTests, BooleanLiteral) { EXPECT_EQ(runSource("var b = true\n"), 0); }

TEST(CodegenTests, UnaryMinus) { EXPECT_EQ(runSource("var x = -42\n"), 0); }

TEST(CodegenTests, UnaryNot) { EXPECT_EQ(runSource("var x = not true\n"), 0); }

TEST(CodegenTests, Comparison) { EXPECT_EQ(runSource("var x = 5 > 3\n"), 0); }

TEST(WarningDiagnostics, EmitsUnreachableCodeWarning) {
  constexpr auto source = R"(
func f() -> void {
    return
    var x: int = 1
}
)";
  AnalysisResult const result = analyzeSource(source, false);
  ASSERT_FALSE(result.hasErrors());
  EXPECT_TRUE(llvm::is_contained(messages(result, AnalysisDiagnosticSeverity::Warning),
                                 "Unreachable code"));
}

TEST(WarningDiagnostics, DoesNotFlagCastAfterFlowNarrowingAsRedundant) {
  constexpr auto source = R"(class Box {
    var value: int

    func new(value: int) {
        self.value = value
    }
}

func readValue(boxed: any) -> int {
    if boxed is not Box {
        return 0
    }
    return (boxed as Box).value
}
)";
  AnalysisResult const result = analyzeSource(source, false);
  ASSERT_FALSE(result.hasErrors());
  EXPECT_FALSE(llvm::is_contained(messages(result, AnalysisDiagnosticSeverity::Warning),
                                  "Redundant cast: expression already has type Box"));
}

TEST(AnalysisWarningTests, CallingAFunctionFieldUsesTheField) {
  // A field holding a function that is only ever called, plain or optional, is used.
  constexpr auto source = R"(class Action {
    let call: func(int) -> int
    var hook: (func(int) -> int)? = null
}

let action = Action(func(x: int) -> int => x + 1)
print(action.call(1))
if action.hook != null {
    print(action.hook(2))
}
)";
  AnalysisResult const result = analyzeSource(source, false);
  ASSERT_FALSE(result.hasErrors()) << firstDiagnostic(result);
  std::vector<std::string> const warnings = messages(result, AnalysisDiagnosticSeverity::Warning);
  EXPECT_FALSE(llvm::is_contained(warnings, "Unused non-exported class field 'call'"));
  EXPECT_FALSE(llvm::is_contained(warnings, "Unused non-exported class field 'hook'"));
}

TEST(AnalysisParseRecoveryTests, CollectsMultipleParserDiagnostics) {
  constexpr auto source = R"(let x = 1
+
let y = 2
/
let z = 3
)";
  auto const errors = messages(analyzeSource(source), AnalysisDiagnosticSeverity::Error);
  EXPECT_GE(countContaining(errors, "Unknown literal"), 2U);
}

TEST(AnalysisParseRecoveryTests, CollectsMultipleLexerDiagnostics) {
  constexpr auto source = R"(let x = 1
$
let y = 2
`
let z = 3
)";
  auto const errors = messages(analyzeSource(source), AnalysisDiagnosticSeverity::Error);
  EXPECT_GE(countContaining(errors, "Unexpected character"), 2U);
}

TEST(AnalysisTypecheckRecoveryTests, SignatureErrorDoesNotCascadeToCallSites) {
  // The errors are in the declarations; calls to them must not add "Function not found" or
  // "Constructor not found", and the class's later methods must still be checked.
  constexpr auto source = R"(class H {
  func withDefault(xs: list<int>, n: int = "a") -> int {
    return xs.len()
  }

  func unknownParam(xs: list<Nope>) -> int {
    return xs.len()
  }
}

func top(xs: list<Missing>) -> int {
  return xs.len()
}

let h = H()
print(h.withDefault([1]))
print(h.unknownParam([1]))
print(top([1]))
)";
  auto const errors = messages(analyzeSource(source), AnalysisDiagnosticSeverity::Error);
  EXPECT_EQ(countContaining(errors, "Default value type str"), 1U);
  EXPECT_EQ(countContaining(errors, "Type 'Nope' not found"), 1U);
  EXPECT_EQ(countContaining(errors, "Type 'Missing' not found"), 1U);
  EXPECT_EQ(countContaining(errors, "not found:"), 0U);
  EXPECT_EQ(countContaining(errors, "Constructor not found"), 0U);
  EXPECT_EQ(countContaining(errors, "Unknown name"), 0U);
  EXPECT_EQ(errors.size(), 3U);
}

TEST(AnalysisTypecheckRecoveryTests, CollectsMultipleErrorsInIfChain) {
  constexpr auto source = R"(class Foo {
    var value: int

    func new(value: int) {
        self.value = value
    }
}
class Bar {
    var value: int

    func new(value: int) {
        self.value = value
    }
}

var foo = Foo(1)
var bar = Bar(1)

if foo < bar {
    let error = true
} else if foo > bar {
    let error = true
}

let x: bool = 4
)";
  auto const errors = messages(analyzeSource(source), AnalysisDiagnosticSeverity::Error);
  EXPECT_GE(errors.size(), 3U);
  EXPECT_EQ(countContaining(errors, "Comparison requires operands of the same enum or class type"),
            2U);
  EXPECT_EQ(std::ranges::count_if(errors,
                                  [](const std::string& message) {
                                    return message.contains("Variable initializer type") &&
                                           message.contains("assignable");
                                  }),
            1);
}

// A property and an enum member that differ only in case.
constexpr auto HOLDER_AND_STATUS_SOURCE = R"(enum Status {
    READY
}

class Holder {
    var ready: int

    func new(value: int) {
        self.ready = value
    }
}

var holder = Holder(1)
var propertyValue = holder.ready
var status: Status = Status.READY
)";

TEST(AnalysisIndexTests, IndexesOnlyResolvedEnumMemberAccesses) {
  AnalysisResult const result = analyzeSource(HOLDER_AND_STATUS_SOURCE);
  ASSERT_FALSE(result.hasErrors()) << firstDiagnostic(result);

  bool sawHolderPropertyAccess = false;
  bool sawSelfPropertyAccess = false;
  for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
    if (occurrence.name != "ready" || !occurrence.isMemberAccess || occurrence.modifiers != 0U ||
        occurrence.fallbackTokenKind != IndexedTokenKind::Property) {
      continue;
    }
    if (occurrence.dotBase == std::optional<std::string>("holder")) {
      sawHolderPropertyAccess = true;
    }
    if (occurrence.dotBase == std::optional<std::string>("self")) {
      sawSelfPropertyAccess = true;
    }
  }
  EXPECT_TRUE(sawHolderPropertyAccess);
  EXPECT_TRUE(sawSelfPropertyAccess);

  bool sawStatusReady = false;
  for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
    if (occurrence.name == "ready" &&
        occurrence.fallbackTokenKind == IndexedTokenKind::EnumMember) {
      FAIL() << "property access was classified as enum member";
    }
    if (occurrence.name == "READY" &&
        occurrence.fallbackTokenKind == IndexedTokenKind::EnumMember) {
      sawStatusReady = true;
    }
  }
  EXPECT_TRUE(sawStatusReady);
}

TEST(AnalysisIndexTests, MemberAccessesCarryDeclarationIdentity) {
  AnalysisResult const result = analyzeSource(HOLDER_AND_STATUS_SOURCE);
  ASSERT_FALSE(result.hasErrors());

  bool sawReadyDeclaration = false;
  bool sawReadyUsageDeclaration = false;
  bool sawEnumDeclaration = false;
  bool sawEnumUsageDeclaration = false;

  for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
    if (occurrence.name == "ready" && occurrence.fallbackTokenKind == IndexedTokenKind::Variable) {
      ASSERT_TRUE(occurrence.declaration.has_value());
      if ((occurrence.modifiers & analysis_index_modifier::DECLARATION) != 0U) {
        sawReadyDeclaration = true;
      }
    }
    if (occurrence.name == "ready" && occurrence.fallbackTokenKind == IndexedTokenKind::Property) {
      ASSERT_TRUE(occurrence.declaration.has_value());
      if ((occurrence.modifiers & analysis_index_modifier::DECLARATION) == 0U) {
        sawReadyUsageDeclaration = true;
      }
    }
    if (occurrence.name == "READY" &&
        occurrence.fallbackTokenKind == IndexedTokenKind::EnumMember) {
      ASSERT_TRUE(occurrence.declaration.has_value());
      if ((occurrence.modifiers & analysis_index_modifier::DECLARATION) != 0U) {
        sawEnumDeclaration = true;
      } else {
        sawEnumUsageDeclaration = true;
      }
    }
  }

  EXPECT_TRUE(sawReadyDeclaration);
  EXPECT_TRUE(sawReadyUsageDeclaration);
  EXPECT_TRUE(sawEnumDeclaration);
  EXPECT_TRUE(sawEnumUsageDeclaration);
}

TEST(AnalysisIndexTests, ValuePositionGenericEnumConstructorIsIndexed) {
  constexpr auto source = R"(enum Outcome<T, E> {
  Ok(T)
  Err(E)
}

func wrap() -> Outcome<int, int> {
  return Outcome<int, int>.Ok(1)
}
)";

  AnalysisResult const result = analyzeSource(source);
  ASSERT_FALSE(result.hasErrors()) << firstDiagnostic(result);

  int resultTypeOccurrenceCount = 0;
  bool sawOkConstructorUsage = false;

  for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
    if (occurrence.name == "Outcome" && occurrence.isTypePosition) {
      ASSERT_TRUE(occurrence.declaration.has_value());
      ++resultTypeOccurrenceCount;
    }
    if (occurrence.name == "Ok" && occurrence.isMemberAccess) {
      ASSERT_TRUE(occurrence.declaration.has_value());
      sawOkConstructorUsage = true;
    }
  }

  EXPECT_GE(resultTypeOccurrenceCount, 2);
  EXPECT_TRUE(sawOkConstructorUsage);
}

TEST(AnalysisIndexTests, NestedMemberAccessPreservesOuterReceiverName) {
  constexpr auto source = R"(class Payload {
    var value: int

    func new(value: int) {
        self.value = value
    }
}

class Holder {
    var payload: Payload

    func new(value: int) {
        self.payload = Payload(value)
    }
}

var holder = Holder(101)
var nestedValue = holder.payload.value
)";

  AnalysisResult const result = analyzeSource(source);
  ASSERT_FALSE(result.hasErrors()) << firstDiagnostic(result);

  bool sawNestedValueAccess = false;
  for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
    if (occurrence.name != "value" || !occurrence.isMemberAccess ||
        occurrence.fallbackTokenKind != IndexedTokenKind::Property) {
      continue;
    }
    if (occurrence.dotBase == std::optional<std::string>("holder")) {
      sawNestedValueAccess = true;
    }
  }

  EXPECT_TRUE(sawNestedValueAccess);
}

TEST(AnalysisIndexTests, UsesOfGenericCodeCarryTheirTypeArguments) {
  constexpr auto source = R"(class Box<T> {
    var val: T

    func new(v: T) {
        self.val = v
    }
    func getVal() -> T {
        return self.val
    }
}

func identity<U>(x: U) -> U {
    return x
}

var intBox = Box(42)
let a = intBox.getVal()
let b = intBox.val
let c = identity("hi")
)";

  AnalysisResult const result = analyzeSource(source);
  ASSERT_FALSE(result.hasErrors()) << firstDiagnostic(result);

  // What hover shows for each use outside the class: `func() -> int`, `int` and
  // `func(str) -> str` (inside it, `self.val` is a `T`).
  auto useOf = [&](const std::string& name) -> lesma::Type* {
    for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
      if (occurrence.name == name && occurrence.dotBase != std::optional<std::string>("self") &&
          (occurrence.modifiers & analysis_index_modifier::DECLARATION) == 0U &&
          occurrence.flowSensitiveType != nullptr) {
        return occurrence.flowSensitiveType;
      }
    }
    return nullptr;
  };
  lesma::Type* getVal = useOf("getVal");
  ASSERT_NE(getVal, nullptr);
  ASSERT_TRUE(getVal->is(BaseType::TY_FUNCTION));
  EXPECT_TRUE(getVal->getReturnType()->is(BaseType::TY_INT));
  lesma::Type* val = useOf("val");
  ASSERT_NE(val, nullptr);
  EXPECT_TRUE(val->is(BaseType::TY_INT));
  lesma::Type* identity = useOf("identity");
  ASSERT_NE(identity, nullptr);
  ASSERT_TRUE(identity->is(BaseType::TY_FUNCTION));
  EXPECT_FALSE(identity->getReturnType()->is(BaseType::TY_GENERIC));
  EXPECT_FALSE(identity->getFields().front()->type->is(BaseType::TY_GENERIC));
}

TEST(AnalysisIndexTests, OptionalFunctionVariablesShowTheirType) {
  constexpr auto source = R"(var handler: (func(int) -> int)? = null
handler = func(x: int) -> int => x + 1
print(handler == null)
)";

  AnalysisResult const result = analyzeSource(source);
  ASSERT_FALSE(result.hasErrors()) << firstDiagnostic(result);

  // Hover shows the declared type, spelled as in the source.
  lesma::Type* declared = nullptr;
  for (const IndexedSymbolOccurrence& occurrence : result.index.symbolOccurrences) {
    lesma::Type* shown = occurrence.flowSensitiveType != nullptr ? occurrence.flowSensitiveType
                                                                 : occurrence.resolvedType;
    if (occurrence.name == "handler" && shown != nullptr) {
      declared = shown;
      break;
    }
  }
  ASSERT_NE(declared, nullptr);
  ASSERT_TRUE(declared->is(BaseType::TY_UNION));
  EXPECT_EQ(declared->toString(), "(func(int) -> int) | null");
}

TEST(AnalysisIndexTests, ImportedModulesAreIndexedDuringTypecheck) {
  AnalysisResult const result = analyzeFile(successTest("import_class_method.les"));
  ASSERT_FALSE(result.hasErrors());

  auto importedIt = result.importedModules.find(
      std::filesystem::weakly_canonical(successTest("class.les")).string());
  ASSERT_NE(importedIt, result.importedModules.end());
  ASSERT_NE(importedIt->second, nullptr);
  EXPECT_FALSE(importedIt->second->index.symbolOccurrences.empty());

  bool sawGetXDeclaration = false;
  for (const IndexedSymbolOccurrence& occurrence : importedIt->second->index.symbolOccurrences) {
    if (occurrence.name == "getX" && occurrence.fallbackTokenKind == IndexedTokenKind::Method &&
        (occurrence.modifiers & analysis_index_modifier::DECLARATION) != 0U) {
      sawGetXDeclaration = true;
    }
  }
  EXPECT_TRUE(sawGetXDeclaration);
}

TEST(TypeIdentity, FunctionTraitBoundsAffectEquality) {
  // fn<T: Iterable>(T) vs fn<T>(T) must not compare equal (same parameter/return shape).
  lesma::Type voidTy(BaseType::TY_VOID);
  lesma::Type genericT(std::string("T"));

  auto makeFn = [&](std::vector<std::vector<std::string>> bounds) -> std::unique_ptr<lesma::Type> {
    std::vector<std::unique_ptr<Field>> fields;
    fields.push_back(std::make_unique<Field>("x", &genericT));
    auto fn = std::make_unique<lesma::Type>(BaseType::TY_FUNCTION, nullptr, std::move(fields));
    fn->setReturnType(&voidTy);
    fn->setGenericParams({"T"});
    fn->setGenericParamTraitBounds(std::move(bounds));
    return fn;
  };

  std::unique_ptr<lesma::Type> bounded = makeFn({{"Iterable"}});
  std::unique_ptr<lesma::Type> unbounded = makeFn({{}});
  EXPECT_FALSE(bounded->isEqual(unbounded.get()));

  std::unique_ptr<lesma::Type> boundedAgain = makeFn({{"Iterable"}});
  EXPECT_TRUE(bounded->isEqual(boundedAgain.get()));
}
} // namespace

// Google Test main function
auto main(int argc, char** argv) -> int {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// The stdlib built into the compiler is generated from src/stdlib at build time; a build-tree
// compiler reads src/stdlib itself, so the two must agree file for file.
TEST(StdlibTests, EmbeddedCopyMatchesTheStdlibOnDisk) {
  ASSERT_FALSE(lesma::Stdlib::isEmbedded()) << "tests run from the build tree read src/stdlib";
  std::set<std::string> onDisk;
  for (const auto& entry : std::filesystem::directory_iterator(lesma::Stdlib::root())) {
    if (entry.path().extension() == ".les") {
      onDisk.insert(entry.path().filename().string());
    }
  }
  std::set<std::string> embedded;
  for (const auto& file : lesma::Stdlib::embeddedFiles()) {
    embedded.insert(std::string(file.name));
    EXPECT_EQ(readFile(lesma::Stdlib::root() + std::string(file.name)), file.contents) << file.name;
    auto buffer =
        lesma::Stdlib::openFile(std::string(lesma::Stdlib::EMBEDDED_ROOT) + std::string(file.name));
    ASSERT_TRUE(buffer) << file.name;
    EXPECT_EQ((*buffer)->getBuffer().str(), std::string(file.contents));
    EXPECT_EQ(*(*buffer)->getBufferEnd(), '\0');
  }
  EXPECT_EQ(onDisk, embedded);
  EXPECT_TRUE(lesma::Stdlib::isPrelude(lesma::Stdlib::preludePath()));
  EXPECT_TRUE(lesma::Stdlib::contains(lesma::Stdlib::modulePath("math.les")));
  EXPECT_FALSE(lesma::Stdlib::contains("/tmp/not-the-stdlib.les"));
}

class ProjectManifestTest : public ::testing::Test {
public:
  std::filesystem::path root;

  auto SetUp() -> void override {
    root = std::filesystem::temp_directory_path() /
           ("lesma-manifest-test-" +
            std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "src" / "deep");
    root = std::filesystem::canonical(root);
  }
  auto TearDown() -> void override { std::filesystem::remove_all(root); }

  static auto write(const std::filesystem::path& path, const std::string& text) -> void {
    std::ofstream(path, std::ios::binary) << text;
  }
  /** The message ProjectManifest::parse rejects \p text with ("" if it is accepted). */
  static auto parseError(const std::string& text) -> std::string {
    try {
      (void) ProjectManifest::parse(text, "/p/les.jsonc");
    } catch (const ProjectManifestError& e) {
      return e.what();
    }
    return "";
  }
};

TEST_F(ProjectManifestTest, ParsesJsonWithCommentsAndTrailingCommas) {
  auto manifest = ProjectManifest::parse(R"(// A project
{
  "name": "hello-app", /* the executable's name */
  "version": "1.2.3-beta.1+build.5",
  "description": "not a // comment, nor a /* comment */",
  "entry": "src/main.les", // relative to this file
  "scripts": ["a", "b",],
}
)",
                                         "/p/les.jsonc");
  EXPECT_EQ(manifest.name, "hello-app");
  EXPECT_EQ(manifest.version, "1.2.3-beta.1+build.5");
  EXPECT_EQ(manifest.description, "not a // comment, nor a /* comment */");
  EXPECT_EQ(manifest.entry, std::filesystem::path("/p/src/main.les"));
  EXPECT_EQ(manifest.unknownFields, std::vector<std::string>{"scripts"});
}

TEST_F(ProjectManifestTest, EntryDefaultsToMainLes) {
  auto manifest = ProjectManifest::parse(R"({"name": "a", "version": "0.1.0"})", "/p/les.jsonc");
  EXPECT_EQ(manifest.entry, std::filesystem::path("/p/main.les"));
  EXPECT_TRUE(manifest.unknownFields.empty());
}

TEST_F(ProjectManifestTest, PlainJsonKeepsPositions) {
  std::string const text = "{ /* a\n b */ \"k\": \"x,}\", // c\n}";
  std::string const plain = ProjectManifest::toPlainJson(text);
  EXPECT_EQ(plain, "{     \n      \"k\": \"x,}\"      \n}");
  EXPECT_EQ(plain.size(), text.size());
}

TEST_F(ProjectManifestTest, RejectsInvalidManifests) {
  EXPECT_EQ(parseError(R"({"version": "0.1.0"})"), "/p/les.jsonc: missing required field \"name\"");
  EXPECT_EQ(parseError(R"({"name": "a"})"), "/p/les.jsonc: missing required field \"version\"");
  EXPECT_EQ(parseError(R"({"name": 1, "version": "0.1.0"})"),
            "/p/les.jsonc: \"name\" must be a string");
  EXPECT_EQ(parseError(R"(["name"])"),
            "/p/les.jsonc: expected an object: { \"name\": ..., \"version\": ... }");
  EXPECT_EQ(parseError("{\n  \"name\": \"a\"\n  \"version\": \"0.1.0\"}"),
            "/p/les.jsonc:3:3: Expected , or } after object property");
  EXPECT_EQ(parseError(R"({"name": "a", /* "version": "0.1.0"})"),
            "/p/les.jsonc: unterminated /* comment");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "entry": "/abs/main.les"})"), "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "entry": ""})"), "");
  for (const char* name : {"", "a b", "../a", "a/b", "-a", "a.b"}) {
    EXPECT_NE(parseError(std::string(R"({"version": "0.1.0", "name": ")") + name + "\"}"), "")
        << name;
  }
  for (const char* version :
       {"", "1", "1.0", "1.0.0.0", "v1.0.0", "1.0.x", "01.0.0", "1.0.0-", "1.0.0-a..b", "1.0.0+"}) {
    EXPECT_NE(parseError(std::string(R"({"name": "a", "version": ")") + version + "\"}"), "")
        << version;
  }
  for (const char* version : {"0.0.0", "10.20.30", "1.0.0-rc.1", "1.0.0+5", "1.0.0-a-b+c.d"}) {
    EXPECT_EQ(parseError(std::string(R"({"name": "a", "version": ")") + version + "\"}"), "")
        << version;
  }
}

TEST_F(ProjectManifestTest, FindsTheNearestManifestAndResolvesInputs) {
  EXPECT_FALSE(ProjectManifest::forInput("src/main.les", root).has_value());
  EXPECT_THROW((void) ProjectManifest::forInput("src", root), ProjectManifestError);

  write(root / "les.jsonc", R"({"name": "app", "version": "0.1.0", "entry": "src/main.les"})");
  // The entry file must exist.
  EXPECT_THROW((void) ProjectManifest::forInput("", root), ProjectManifestError);
  write(root / "src" / "main.les", "print(1)\n");

  EXPECT_EQ(ProjectManifest::find(root / "src" / "deep"), root / "les.jsonc");
  for (const auto& [input, cwd] : std::vector<std::pair<std::string, std::filesystem::path>>{
           {"", root},
           {"", root / "src" / "deep"},
           {".", root},
           {"..", root / "src"},
           {"les.jsonc", root},
           {(root / "les.jsonc").string(), root / "src"},
           {root.string(), root / "src"}}) {
    auto manifest = ProjectManifest::forInput(input, cwd);
    ASSERT_TRUE(manifest.has_value()) << input;
    EXPECT_EQ(manifest->name, "app");
    EXPECT_EQ(manifest->path, root / "les.jsonc");
    EXPECT_EQ(manifest->entry, root / "src" / "main.les");
    EXPECT_EQ(manifest->defaultExecutablePath(), root / "build" / "app");
  }
  // A source file is not a project, even inside one; a directory is only its own project.
  EXPECT_FALSE(ProjectManifest::forInput("src/main.les", root).has_value());
  EXPECT_THROW((void) ProjectManifest::forInput("src", root), ProjectManifestError);
}

TEST_F(ProjectManifestTest, ParsesLibExportsAndDependencies) {
  auto manifest = ProjectManifest::parse(R"({
  "name": "webapp",
  "version": "0.3.0",
  "lib": "src/lib.les",
  "exports": { "router": "src/router.les", "json_io": "./io/json.les" },
  "dependencies": {
    "httpx": "alin/httpx@1.4.0",
    "utils": { "path": "../utils/" },
    "abs": { "path": "/opt/abs" },
  },
  "devDependencies": { "check": "some-org/check.les_x@0.2.0-rc.1" },
})",
                                         "/p/les.jsonc");
  ASSERT_TRUE(manifest.lib.has_value());
  EXPECT_EQ(*manifest.lib, std::filesystem::path("/p/src/lib.les"));
  EXPECT_EQ(manifest.exports.size(), 2U);
  EXPECT_EQ(manifest.exports.at("router"), std::filesystem::path("/p/src/router.les"));
  EXPECT_EQ(manifest.exports.at("json_io"), std::filesystem::path("/p/io/json.les"));
  // Sorted by name, devDependencies last.
  ASSERT_EQ(manifest.dependencies.size(), 4U);
  EXPECT_EQ(manifest.dependencies[0].name, "abs");
  EXPECT_EQ(manifest.dependencies[1].name, "httpx");
  EXPECT_EQ(manifest.dependencies[2].name, "utils");
  EXPECT_EQ(manifest.dependencies[3].name, "check");
  EXPECT_TRUE(manifest.dependencies[3].dev);
  EXPECT_FALSE(manifest.dependencies[1].dev);

  const DependencySpec* httpx = manifest.findDependency("httpx", false);
  ASSERT_NE(httpx, nullptr);
  ASSERT_FALSE(httpx->isPath());
  EXPECT_EQ(httpx->github().package.owner(), "alin");
  EXPECT_EQ(httpx->github().package.repo(), "httpx");
  EXPECT_EQ(httpx->github().minimum, *SemVer::parse("1.4.0"));
  EXPECT_EQ(httpx->describe(), "alin/httpx@1.4.0");

  const DependencySpec* utils = manifest.findDependency("utils", false);
  ASSERT_NE(utils, nullptr);
  ASSERT_TRUE(utils->isPath());
  EXPECT_EQ(utils->path().directory, std::filesystem::path("/utils"));
  EXPECT_EQ(manifest.findDependency("abs", false)->path().directory,
            std::filesystem::path("/opt/abs"));

  EXPECT_EQ(manifest.findDependency("check", false), nullptr);
  const DependencySpec* check = manifest.findDependency("check", true);
  ASSERT_NE(check, nullptr);
  EXPECT_EQ(check->github().package.str(), "some-org/check.les_x");
  EXPECT_EQ(check->github().minimum.prerelease, (std::vector<std::string>{"rc", "1"}));
  EXPECT_TRUE(manifest.unknownFields.empty());
}

TEST_F(ProjectManifestTest, RejectsInvalidDependencies) {
  auto withDependency = [](const std::string& key, const std::string& spec) -> std::string {
    return parseError(R"({"name": "a", "version": "0.1.0", "dependencies": {")" + key +
                      "\": " + spec + "}}");
  };
  EXPECT_EQ(withDependency("httpx", R"("alin/httpx@1.4.0")"), "");
  // The key is the name files import, so it must be an identifier and not a stdlib module.
  for (const char* key : {"my-lib", "1lib", "a.b", "", "if", "import"}) {
    EXPECT_NE(withDependency(key, R"("alin/httpx@1.4.0")"), "") << key;
  }
  EXPECT_EQ(withDependency("math", R"({"path": "../math"})"),
            "/p/les.jsonc: dependency \"math\": `math` is a standard library module; give the "
            "dependency another name (the key is the name it is imported by)");
  EXPECT_NE(withDependency("base", R"({"path": "../base"})"), "");
  // A minimum version: no ranges or operators.
  for (const char* spec :
       {R"("alin/httpx@^1.4.0")", R"("alin/httpx@~1.4.0")", R"("alin/httpx@>=1.4.0")",
        R"("alin/httpx@1.x")", R"("alin/httpx@*")", R"("alin/httpx@1.4.0 || 2.0.0")",
        R"("alin/httpx@v1.4.0")", R"("alin/httpx@")"}) {
    std::string const error = withDependency("httpx", spec);
    EXPECT_NE(error.find("a version is a minimum"), std::string::npos) << spec << ": " << error;
  }
  for (const char* spec :
       {R"("alin/httpx")", R"("httpx@1.0.0")", R"("/httpx@1.0.0")", R"("alin/@1.0.0")",
        R"("-alin/httpx@1.0.0")", R"("al in/httpx@1.0.0")", R"("alin/httpx@1.0")", R"(1)",
        R"({"path": 1})", R"({"path": ""})", R"({"path": "x", "other": 1})", R"({"git": "x"})"}) {
    EXPECT_NE(withDependency("httpx", spec), "") << spec;
  }
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "dependencies": {"x": "a/b@1.0.0"},
                          "devDependencies": {"x": "a/b@1.0.0"}})"),
            "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "dependencies": []})"), "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "lib": "lib.txt"})"), "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "lib": "/abs/lib.les"})"), "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "exports": {"a-b": "x.les"}})"), "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "exports": {"x": 1}})"), "");
  EXPECT_NE(parseError(R"({"name": "a", "version": "0.1.0", "exports": ["x.les"]})"), "");
}

TEST_F(ProjectManifestTest, RequirementsAcceptTheirCompatibilityLine) {
  auto v = [](const char* text) -> SemVer { return *SemVer::parse(text); };
  // The manifest's versions are SemVer's (Package/SemVer.h), compatibility lines included.
  Requirement const http = ProjectManifest::parseRequirement("Alin/HTTP@1.4.0");
  EXPECT_EQ(http.package.str(), "alin/http"); // GitHub names are case-insensitive
  EXPECT_TRUE(v("1.4.0").satisfiesMinimum(http.minimum));
  EXPECT_TRUE(v("1.9.2").satisfiesMinimum(http.minimum));
  EXPECT_FALSE(v("1.3.9").satisfiesMinimum(http.minimum));
  EXPECT_FALSE(v("2.0.0").satisfiesMinimum(http.minimum));
  EXPECT_FALSE(v("1.4.1-rc.1").satisfiesMinimum(http.minimum));
  // Below 1.0.0 the line is the minor version.
  Requirement const toml = ProjectManifest::parseRequirement("alin/toml@0.3.1");
  EXPECT_TRUE(v("0.3.7").satisfiesMinimum(toml.minimum));
  EXPECT_FALSE(v("0.4.0").satisfiesMinimum(toml.minimum));
  EXPECT_THROW((void) ProjectManifest::parseRequirement("alin/http.git@1.0.0"),
               ProjectManifestError);
  EXPECT_NE(parseError(R"({"name": "a", "version": "1.0"})"), "");
  EXPECT_EQ(parseError(R"({"name": "a", "version": "1.0.0-rc.1+b5"})"), "");
}

TEST_F(ProjectManifestTest, LibraryPackagesNeedNoEntryButTheirModules) {
  write(root / "les.jsonc", R"({"name": "lib", "version": "0.1.0", "lib": "src/lib.les"})");
  // `lib` must exist; the entry need not, unless the project is run.
  EXPECT_THROW((void) ProjectManifest::load(root / "les.jsonc"), ProjectManifestError);
  write(root / "src" / "lib.les", "export func f() -> int {\n  return 1\n}\n");
  ProjectManifest const manifest = ProjectManifest::load(root / "les.jsonc");
  EXPECT_FALSE(manifest.entryExists());
  try {
    (void) ProjectManifest::forInput("", root);
    ADD_FAILURE() << "a library without an entry file was run";
  } catch (const ProjectManifestError& e) {
    EXPECT_NE(std::string(e.what()).find("a package with only \"lib\""), std::string::npos)
        << e.what();
  }
  write(root / "les.jsonc", R"({"name": "lib", "version": "0.1.0", "exports": {"x": "x.les"}})");
  EXPECT_THROW((void) ProjectManifest::load(root / "les.jsonc"), ProjectManifestError);
}

class PackageGraphTest : public ProjectManifestTest {
public:
  /** Writes a package at root/\p dir with \p manifestBody (inside the object, after the name and
   *  version) and its lib `lib.les`. */
  auto package(const std::string& dir, const std::string& manifestBody) -> std::filesystem::path {
    std::filesystem::create_directories(root / dir);
    write(root / dir / "les.jsonc", R"({"name": ")" +
                                        std::filesystem::path(dir).filename().string() +
                                        R"(", "version": "1.0.0", "lib": "lib.les")" +
                                        (manifestBody.empty() ? "" : ", " + manifestBody) + "}");
    write(root / dir / "lib.les", "export func f() -> int {\n  return 1\n}\n");
    return root / dir;
  }
  static auto failure(const std::function<void()>& load) -> std::string {
    try {
      load();
    } catch (const ProjectManifestError& e) {
      return e.what();
    }
    return "";
  }
};

TEST_F(PackageGraphTest, FollowsPathDependenciesOnce) {
  // app -> {left, right}, left -> base, right -> base, base -> app (a cycle between packages).
  package("app", R"("dependencies": {"left": {"path": "../left"}, "right": {"path": "../right"}},
                    "devDependencies": {"tool": {"path": "../tool"}})");
  package("left", R"("dependencies": {"shared": {"path": "../base"}})");
  package("right", R"("dependencies": {"core": {"path": "../base/"}},
                      "devDependencies": {"missing": {"path": "../nowhere"}})");
  package("base", R"("dependencies": {"app": {"path": "../app"}})");
  package("tool", "");
  auto graph = PackageGraph::load(root / "app" / "les.jsonc");
  ASSERT_NE(graph, nullptr);
  EXPECT_EQ(graph->allPackages().size(), 5U);
  const Package& app = graph->root();
  EXPECT_EQ(app.manifest.name, "app");
  EXPECT_EQ(app.root, root / "app");
  ASSERT_NE(app.findDependency("tool"), nullptr); // the root's devDependencies count
  const Package* left = app.findDependency("left")->package;
  const Package* right = app.findDependency("right")->package;
  ASSERT_NE(left, nullptr);
  ASSERT_NE(right, nullptr);
  // One package, whatever it is called and however its path is written.
  EXPECT_EQ(left->findDependency("shared")->package, right->findDependency("core")->package);
  EXPECT_EQ(right->findDependency("missing"), nullptr); // a dependency's devDependencies do not
  EXPECT_EQ(left->findDependency("shared")->package->findDependency("app")->package, &app);
  EXPECT_EQ(graph->packageAt(root / "left"), left);

  // Files belong to the innermost package; the stdlib to none.
  std::filesystem::create_directories(root / "app" / "src");
  EXPECT_EQ(graph->packageContaining((root / "app" / "src" / "x.les").string()), &app);
  EXPECT_EQ(graph->packageContaining((root / "left" / "lib.les").string()), left);
  EXPECT_EQ(graph->packageContaining((root / "elsewhere.les").string()), nullptr);
  EXPECT_EQ(graph->packageContaining(Stdlib::modulePath("math.les")), nullptr);
}

TEST_F(PackageGraphTest, ResolvesImportsThroughTheImportersManifest) {
  package("app", R"("dependencies": {"web": {"path": "../web"}, "httpx": "alin/httpx@1.4.0"})");
  package("web",
          R"("exports": {"router": "router.les"}, "dependencies": {"util": {"path": "../util"}})");
  write(root / "web" / "router.les", "");
  package("util", "");
  write(root / "app" / "main.les", "");
  auto graph = PackageGraph::load(root / "app" / "les.jsonc");
  std::string const main = (root / "app" / "main.les").string();
  using Kind = PackageGraph::NamedImport::Kind;

  auto web = graph->resolveNamedImport(main, "web", "");
  EXPECT_EQ(web.kind, Kind::Module);
  EXPECT_EQ(web.path, (root / "web" / "lib.les").string());
  auto router = graph->resolveNamedImport(main, "web", "router");
  EXPECT_EQ(router.kind, Kind::Module);
  EXPECT_EQ(router.path, (root / "web" / "router.les").string());
  EXPECT_EQ(graph->resolveNamedImport(main, "web", "nope").kind, Kind::Error);
  // Only the importer's own dependencies: `util` is web's.
  EXPECT_EQ(graph->resolveNamedImport(main, "util", "").kind, Kind::NotADependency);
  EXPECT_EQ(graph->resolveNamedImport((root / "web" / "lib.les").string(), "util", "").kind,
            Kind::Module);
  EXPECT_EQ(graph->resolveNamedImport(main, "math", "").kind, Kind::NotADependency);
  auto httpx = graph->resolveNamedImport(main, "httpx", "");
  EXPECT_EQ(httpx.kind, Kind::Error);
  EXPECT_EQ(httpx.error,
            "Dependency `httpx` (alin/httpx@1.4.0) is not installed; run `lesma install`");

  // Path imports stay inside their package.
  EXPECT_EQ(graph->checkPathImport(main, (root / "app" / "src" / "x.les").string(), "src/x.les"),
            "");
  EXPECT_NE(graph->checkPathImport(main, (root / "web" / "router.les").string(), "x")
                .find("leaves package `app`"),
            std::string::npos);
  EXPECT_NE(graph
                ->checkPathImport((root / "web" / "lib.les").string(),
                                  (root / "app" / "main.les").string(), "x")
                .find("leaves package `web`"),
            std::string::npos);
}

TEST_F(PackageGraphTest, ReportsDependenciesThatCannotBeLoaded) {
  package("app", R"("dependencies": {"gone": {"path": "../gone"}})");
  EXPECT_EQ(failure([&]() { (void) PackageGraph::load(root / "app" / "les.jsonc"); }),
            (root / "app" / "les.jsonc").string() +
                ": dependency \"gone\": directory not found: " + (root / "gone").string());
  std::filesystem::create_directories(root / "gone");
  EXPECT_EQ(failure([&]() { (void) PackageGraph::load(root / "app" / "les.jsonc"); }),
            (root / "app" / "les.jsonc").string() + ": dependency \"gone\": no les.jsonc in " +
                (root / "gone").string());
  write(root / "gone" / "les.jsonc", R"({"name": "gone"})");
  EXPECT_EQ(failure([&]() { (void) PackageGraph::load(root / "app" / "les.jsonc"); }),
            (root / "gone" / "les.jsonc").string() + ": missing required field \"version\"");
}

TEST_F(PackageGraphTest, GitHubDependenciesComeFromTheResolver) {
  package("app", R"("dependencies": {"httpx": "alin/httpx@1.4.0"})");
  package("store/alin/httpx", R"("dependencies": {"urls": "alin/urls@0.3.0"})");
  package("store/alin/urls", "");
  std::vector<std::string> asked;
  auto resolver = [&](const Requirement& dependency,
                      const Package& dependent) -> std::optional<PackageGraph::InstalledPackage> {
    asked.push_back(dependent.manifest.name + " -> " + dependency.str());
    return PackageGraph::InstalledPackage{
        .root = root / "store" / dependency.package.owner() / dependency.package.repo(),
        .identity = RegistryIdentity{.package = dependency.package, .version = dependency.minimum}};
  };
  auto graph = PackageGraph::load(root / "app" / "les.jsonc", resolver);
  EXPECT_EQ(asked,
            (std::vector<std::string>{"app -> alin/httpx@1.4.0", "httpx -> alin/urls@0.3.0"}));
  const Package* httpx = graph->root().findDependency("httpx")->package;
  ASSERT_NE(httpx, nullptr);
  ASSERT_TRUE(httpx->registry.has_value());
  EXPECT_EQ(httpx->describe(), "httpx 1.4.0 (alin/httpx)");
  EXPECT_NE(httpx->findDependency("urls")->package, nullptr);

  // A package from GitHub is self-contained: a path dependency would name a directory of its
  // author's machine.
  package("store/alin/httpx", R"("dependencies": {"util": {"path": "../../../util"}})");
  package("util", "");
  std::string const error =
      failure([&]() { (void) PackageGraph::load(root / "app" / "les.jsonc", resolver); });
  EXPECT_NE(error.find("httpx 1.4.0 (alin/httpx) is a package from GitHub, which may not have path "
                       "dependencies"),
            std::string::npos)
      << error;
}

TEST_F(PackageGraphTest, RegistryPackagesGetMachineIndependentSymbols) {
  // The same package version installed in two places (two machines' stores), and another major.
  auto identity = [](const char* version) -> RegistryIdentity {
    return RegistryIdentity{.package = PackageId::make("alin", "http.les"),
                            .version = *SemVer::parse(version)};
  };
  for (const char* dir : {"a/http", "b/http", "c/http", "d/http", "e/http", "local/http"}) {
    std::filesystem::create_directories(root / dir / "src");
  }
  PackageGraph graph;
  ProjectManifest manifest = ProjectManifest::parse(R"({"name": "http", "version": "1.4.2"})",
                                                    root / "a" / "http" / "les.jsonc");
  graph.addPackage(root / "local", manifest); // the root project: not from a registry
  graph.addPackage(root / "a" / "http", manifest, identity("1.4.2"));
  graph.addPackage(root / "b" / "http", manifest, identity("1.9.0"));
  graph.addPackage(root / "c" / "http", manifest, identity("2.0.0"));
  graph.addPackage(root / "d" / "http", manifest, identity("0.3.1"));
  graph.addPackage(root / "e" / "http", manifest, identity("0.4.0"));
  auto file = [&](const char* dir) -> std::string {
    return (root / dir / "src" / "router.les").string();
  };
  EXPECT_EQ(graph.registryModulePath(file("a/http")), "<alin/http.les@1>/src/router.les");
  EXPECT_EQ(graph.registryModulePath(file("d/http")), "<alin/http.les@0.3>/src/router.les");
  EXPECT_EQ(graph.registryModulePath(file("local/http")), std::nullopt);

  using namespace lesma::MangleUtils;
  std::string const prefix = getModuleSymbolPrefix(file("a/http"), &graph);
  EXPECT_EQ(prefix, getModuleSymbolPrefix(file("b/http"), &graph));
  EXPECT_NE(prefix, getModuleSymbolPrefix(file("c/http"), &graph));
  // Below 1.0.0 each minor version is a line of its own.
  EXPECT_NE(getModuleSymbolPrefix(file("d/http"), &graph),
            getModuleSymbolPrefix(file("e/http"), &graph));
  EXPECT_NE(prefix, getModuleSymbolPrefix(file("local/http"), &graph));
  EXPECT_TRUE(std::regex_match(prefix, std::regex("router#[0-9a-f]{8}"))) << prefix;
  EXPECT_EQ(getGlobalVariableSymbolName(file("a/http"), "count", &graph),
            getGlobalVariableSymbolName(file("b/http"), "count", &graph));
  EXPECT_NE(getGlobalVariableSymbolName(file("a/http"), "count", &graph),
            getGlobalVariableSymbolName(file("c/http"), "count", &graph));
  EXPECT_EQ(getImportedModuleInitSymbolName(file("a/http"), &graph),
            getImportedModuleInitSymbolName(file("b/http"), &graph));
  EXPECT_EQ(getImportedModuleFiniSymbolName(file("a/http"), &graph),
            getImportedModuleFiniSymbolName(file("b/http"), &graph));
  EXPECT_NE(getImportedModuleInitSymbolName(file("a/http"), &graph),
            getImportedModuleInitSymbolName(file("c/http"), &graph));
  // Path dependencies and loose files keep their path-based names.
  EXPECT_EQ(getModuleSymbolPrefix(file("local/http"), &graph),
            getModuleSymbolPrefix(file("local/http"), nullptr));
  EXPECT_NE(getModuleSymbolPrefix(file("a/http"), nullptr),
            getModuleSymbolPrefix(file("b/http"), nullptr));
}

TEST(TypecheckerInstantiation, ChecksAGenericFunctionForItsTypeArguments) {
  AnalysisResult analysis = analyzeSource(R"(
func describe<U>(_x: U) -> str {
  return "anything"
}

func describe(_x: str) -> str {
  return "str"
}

func pick<T>(x: T) -> str {
  let copy: T = x
  return describe(copy)
}

func twice<T>(x: T) -> T {
  return x + x
}

class Box<T> {
  var value: T

  func new(value: T) {
    self.value = value
  }

  func get() -> T {
    return self.value
  }
}

let b = Box<int>(1)
print(pick(1))
print(pick("a"))
print(twice(2))
print(b.get())
)");
  ASSERT_FALSE(analysis.hasErrors()) << firstDiagnostic(analysis);
  ASSERT_NE(analysis.checker, nullptr);
  TypeInterner types([&analysis](std::unique_ptr<lesma::Type> t) -> lesma::Type* {
    analysis.typeCache.push_back(std::move(t));
    return analysis.typeCache.back().get();
  });
  lesma::Type* const intType = types.integer(64, true);
  lesma::Type* const strClass = analysis.rootScope->lookupType("str");
  ASSERT_NE(strClass, nullptr);
  lesma::Type* const strType = types.pointerTo(strClass);
  lesma::Type* const boolType = types.primitive(BaseType::TY_BOOL);

  const FuncDecl* pick = nullptr;
  const FuncDecl* twice = nullptr;
  const FuncDecl* get = nullptr;
  for (Statement* stmt : analysis.parser->getAst()->getChildren()) {
    if (auto* func = llvm::dyn_cast<FuncDecl>(stmt)) {
      pick = func->getName() == "pick" ? func : pick;
      twice = func->getName() == "twice" ? func : twice;
    } else if (auto* cls = llvm::dyn_cast<Class>(stmt)) {
      for (FuncDecl* method : cls->getMethods()) {
        get = method->getName() == "get" ? method : get;
      }
    }
  }
  ASSERT_NE(pick, nullptr);
  ASSERT_NE(twice, nullptr);
  ASSERT_NE(get, nullptr);

  // The overload a call in the body resolves to follows the type arguments.
  auto calleeIsGeneric = [&](lesma::Type* argument) -> bool {
    std::string error;
    lesma::Value* symbol =
        analysis.checker->checkInstantiation(pick, nullptr, {{"T", argument}}, error);
    EXPECT_NE(symbol, nullptr) << error;
    if (symbol == nullptr) {
      return false;
    }
    EXPECT_TRUE(symbol->getType()->getFields()[0]->type->isEqual(argument));
    auto* ret = llvm::cast<Return>(pick->getBody()->getChildren().back());
    auto* call = llvm::cast<FuncCall>(ret->getValue());
    EXPECT_TRUE(call->getArguments()[0]->getCheckedType()->isEqual(argument));
    return !call->getResolvedSymbol()->getType()->getGenericParams().empty();
  };
  EXPECT_TRUE(calleeIsGeneric(intType));
  EXPECT_FALSE(calleeIsGeneric(strType));

  std::string error;
  lesma::Value* twiceInt = analysis.checker->checkInstantiation(twice, nullptr, {{"T", intType}}, error);
  ASSERT_NE(twiceInt, nullptr) << error;
  EXPECT_TRUE(twiceInt->getType()->getReturnType()->isEqual(intType));
  // `bool + bool` does not check: the instantiation is reported, and the checker still works.
  EXPECT_EQ(analysis.checker->checkInstantiation(twice, nullptr, {{"T", boolType}}, error),
            nullptr);
  EXPECT_FALSE(error.empty());
  EXPECT_NE(analysis.checker->checkInstantiation(twice, nullptr, {{"T", intType}}, error), nullptr);

  // A method of a generic class, for one of the class's specializations.
  lesma::Type* boxOfInt = nullptr;
  for (const auto& [name, type] : analysis.specializedClassTypes) {
    if (type->getDisplayName().starts_with("Box<")) {
      boxOfInt = type;
    }
  }
  ASSERT_NE(boxOfInt, nullptr);
  lesma::Value* getInt = analysis.checker->checkInstantiation(get, boxOfInt, {{"T", intType}}, error);
  ASSERT_NE(getInt, nullptr) << error;
  EXPECT_TRUE(getInt->getType()->getReturnType()->isEqual(intType));
  EXPECT_TRUE(TypeUtils::pointeeOrSelf(getInt->getType()->getFields()[0]->type)->isEqual(boxOfInt));
}

TEST(LesmaIRTests, LoweredProgramsAreWellFormed) {
  // What lowers must be structurally valid; what does not lower yet says so (a CodegenError).
  auto validate = [](const std::string& path) -> std::vector<std::string> {
    auto opts = std::make_unique<Options>();
    opts->sourceType = SourceType::FILE;
    opts->source = path;
    opts->buildIndex = false;
    AnalysisResult analysis = analyze(std::move(opts));
    if (analysis.hasErrors()) {
      return {"typecheck failed for " + path};
    }
    try {
      ir::Program program = ir::lowerProgram(analysis);
      ir::lowerArcProgram(program);
      return ir::validateProgram(program);
    } catch (const CodegenError&) {
      return {};
    }
  };
  std::filesystem::path const successDir =
      std::filesystem::path(__FILE__).parent_path() / "lesma" / "success";
  ASSERT_TRUE(std::filesystem::exists(successDir));
  int tested = 0;
  for (const auto& entry : std::filesystem::directory_iterator(successDir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".les") {
      continue;
    }
    auto errs = validate(entry.path().string());
    EXPECT_TRUE(errs.empty()) << entry.path().filename().string() << ": "
                              << (errs.empty() ? "" : errs.front());
    ++tested;
  }
  EXPECT_GT(tested, 100);
}

// These run in this process.
TEST(LesmaIRTests, CompileAndRunArithmetic) {
  auto opts = std::make_unique<Options>();
  opts->sourceType = SourceType::FILE;
  opts->source = successTest("arithmetic.les").string();
  opts->buildIndex = false;
  opts->skipFunctionBodiesOf = nullptr;
  AnalysisResult analysis = analyze(std::move(opts));
  ASSERT_FALSE(analysis.hasErrors());
  int const rc = backend::IrBackend::compileProgram(
      analysis, backend::IrCompileOptions{
                    .buildProfile = BuildProfile::Debug,
                    .jit = true,
                    .programArgs = {analysis.mainFilePath},
                });
  EXPECT_EQ(rc, 0);
}

TEST(LesmaIRTests, CompileAndRunCoreBatch) {
  const std::vector<std::string> files = {
      "arithmetic.les",
      "assignment.les",
      "assignop.les",
      "assignop_compound_mod_mul_div.les",
      "bitwise.les",
      "boolean.les",
      "comparison.les",
      "if.les",
      "while.les",
      "for_in_range.les",
      "func.les",
      "defer.les",
      "class.les",
      "enum.les",
      "match.les",
      "union.les",
      "optional.les",
      "closure.les",
      "generics.les",
      "list.les",
  };
  int passed = 0;
  for (const std::string& name : files) {
    auto path = successTest(name);
    if (!std::filesystem::exists(path)) {
      continue;
    }
    std::fprintf(stderr, "  [IR] %s ...\n", name.c_str());
    std::fflush(stderr);
    auto opts = std::make_unique<Options>();
    opts->sourceType = SourceType::FILE;
    opts->source = path.string();
    opts->buildIndex = false;
    opts->skipFunctionBodiesOf = nullptr;
    AnalysisResult analysis = analyze(std::move(opts));
    if (analysis.hasErrors()) {
      ADD_FAILURE() << name << ": analyze failed";
      continue;
    }
    try {
      int const rc = backend::IrBackend::compileProgram(
          analysis, backend::IrCompileOptions{
                        .buildProfile = BuildProfile::Debug,
                        .jit = true,
                        .programArgs = {analysis.mainFilePath},
                    });
      if (rc == 0) {
        ++passed;
      } else {
        ADD_FAILURE() << name << ": exit code " << rc;
      }
    } catch (const std::exception& ex) {
      ADD_FAILURE() << name << ": exception: " << ex.what();
    }
  }
  EXPECT_GT(passed, 0);
}
