#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>

#include "liblesma/Backend/LlvmEmitter.h"
#include "liblesma/Backend/ObjectCache.h"
#include "liblesma/Common/BuildProfile.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/IR/Effects.h"
#include "liblesma/IR/IR.h"

namespace lesma {
class Timer;
}

namespace lesma::backend {

struct IrCompileOptions {
  BuildProfile buildProfile = BuildProfile::Debug;
  bool jit = true;
  bool dumpIr = false;
  bool emitDebugInfo = false;
  bool emitArcDebug = false;
  bool emitArcTrace = false;
  std::string output;
  std::vector<std::string> programArgs;
  Timer* timer = nullptr;
};

/// The LesmaIR backend: from an analyzed program to a run or an executable,
/// and from an analyzed stdlib module to the object that ships with the compiler.
///
/// A program is one object (everything `main` reaches, generic code instantiated for its
/// types) linked with the shipped object of each stdlib module it imports and, when the object
/// cache is on, a cached object of each of its own imports. Without the stdlib's objects (an
/// edited stdlib, `-g`, `--arc-debug`, `-d ir`) all of it is the program's object.
class IrBackend {
public:
  /// A module's object made apart from the program (a stdlib module's, shipped; one of the
  /// program's own imports, cached): its file and what it holds.
  struct ShippedModule {
    std::string path;
    ObjectCache::Objects objects;
  };
  /// The objects a program is linked with, found before it is compiled.
  struct PrebuiltObjects {
    /// By module file: the stdlib's and those of the program's own imports found in the cache.
    std::map<std::string, ShippedModule> modules;
    /// The program's own imports whose objects are not cached yet, each after those it imports:
    /// built (and cached) when the program is compiled.
    std::vector<std::string> toBuild;
    /// The program's own imports whose bodies were not checked because their object was
    /// cached: their warnings are those saved with the object (`replayModuleWarnings`).
    std::vector<std::string> fromCache;
  };

  /// Lowers \p analysis to LesmaIR, makes its reference counting explicit, emits LLVM IR, and
  /// runs the program or links an executable; the program's exit code, or 0 for a link.
  [[nodiscard]] static auto compileProgram(const AnalysisResult& analysis,
                                           const IrCompileOptions& options) -> int;
  /// The same, linked with \p prebuilt (`findPrebuiltObjects`; none: everything is compiled
  /// into the program's object).
  [[nodiscard]] static auto compileProgram(const AnalysisResult& analysis,
                                           const IrCompileOptions& options,
                                           std::optional<PrebuiltObjects> prebuilt) -> int;
  /// The objects \p analysis's program can be linked with: the stdlib's shipped objects and,
  /// with the object cache on, the cached objects of its own imports. None when the stdlib's
  /// are not all there. Throws FunctionBodiesNeeded when a module whose bodies were not checked
  /// has no object after all: the program is analyzed again with every body.
  [[nodiscard]] static auto findPrebuiltObjects(const AnalysisResult& analysis,
                                                const IrCompileOptions& options)
      -> std::optional<PrebuiltObjects>;
  /// Puts the warnings saved with each of \p prebuilt's cached objects in place of those its
  /// module's unchecked bodies could not give.
  static auto replayModuleWarnings(AnalysisResult& analysis, const PrebuiltObjects& prebuilt)
      -> void;
  /// Whether an object of the program's own module \p path was built from exactly \p source,
  /// for \p profile: then its bodies need not be checked (Typechecker::skipBodiesOf). A module
  /// it imports may have changed since, which `findPrebuiltObjects` finds.
  [[nodiscard]] static auto mayHaveModuleObject(const std::string& path, llvm::StringRef source,
                                                BuildProfile profile) -> bool;
  /// Compiles the stdlib module at \p modulePath (which \p analysis, of a program importing
  /// it, covers) into its object in \p dir, for the baseline CPU; for a release build its
  /// optimized IR is written beside it.
  static auto buildStdlibObject(const AnalysisResult& analysis, const std::string& modulePath,
                                const std::string& dir, BuildProfile profile) -> void;

private:

  /// The file of the object of the stdlib module \p modulePath in \p dir: named by a hash of
  /// the sources it is built from (its own, the prelude's, those of the modules it imports), the
  /// compiler build, the target and the profile, so a file that exists is the right one.
  [[nodiscard]] static auto stdlibObjectPath(const std::string& dir, const std::string& modulePath,
                                             const AnalysisResult& analysis,
                                             const llvm::TargetMachine& machine,
                                             BuildProfile profile) -> std::string;
  /// The cache file of the object of the program's own module \p modulePath in the cache
  /// \p dir: named by a hash of the sources it is built from (its own and those of every module
  /// it imports, by full path), its symbol prefix, the compiler build, the target and the profile.
  [[nodiscard]] static auto moduleObjectPath(const std::string& dir, const std::string& modulePath,
                                             const AnalysisResult& analysis,
                                             const llvm::TargetMachine& machine,
                                             BuildProfile profile) -> std::string;
  /// The program's own (non-stdlib) imports, each after those it imports; none when they import
  /// each other or the program's file, which then stay one object.
  [[nodiscard]] static auto ownModulesInOrder(const AnalysisResult& analysis)
      -> std::optional<std::vector<std::string>>;
  /// Adds to \p prebuilt the cached object of each of the program's own imports, or names it to
  /// build.
  static auto findOwnModuleObjects(const AnalysisResult& analysis,
                                   const llvm::TargetMachine& machine, BuildProfile profile,
                                   PrebuiltObjects& prebuilt) -> void;
  /// Builds the objects \p prebuilt names to build into the cache, with the warnings their
  /// modules gave and the marker of their sources.
  static auto buildOwnModuleObjects(const AnalysisResult& analysis, BuildProfile profile,
                                    PrebuiltObjects& prebuilt) -> void;
  /// The marker that an object of the program's own module \p path was built from the source
  /// with hash \p sourceHash (`mayHaveModuleObject`).
  [[nodiscard]] static auto moduleSourceMarkerPath(const std::string& dir, const std::string& path,
                                                   std::uint64_t sourceHash, BuildProfile profile)
      -> std::string;
  /// Where a cached module object's warnings are kept.
  [[nodiscard]] static auto warningsPath(const std::string& objectPath) -> std::string;
  /// Saves the warnings of the module \p modulePath that \p analysis gave beside its object.
  static auto writeModuleWarnings(const AnalysisResult& analysis, const std::string& modulePath,
                                  const std::string& objectPath) -> void;
  /// Compiles the module at \p modulePath alone into \p objectPath, with the facts and (for a
  /// release build) the optimized IR programs read beside it. \p isPrebuilt names the modules
  /// whose objects are at \p dependencies: every module it reaches.
  [[nodiscard]] static auto buildModuleObject(
      const AnalysisResult& analysis, const std::string& modulePath,
      const std::vector<std::string>& dependencies,
      const std::function<bool(const std::string&)>& isPrebuilt, const std::string& objectPath,
      BuildProfile profile) -> ObjectCache::Objects;
  /// The shipped objects of every stdlib module of the program, by module file; none unless
  /// all of them exist (a module's object calls into those of the modules it imports).
  [[nodiscard]] static auto shippedObjects(const AnalysisResult& analysis,
                                           const llvm::TargetMachine& machine,
                                           const IrCompileOptions& options)
      -> std::optional<std::map<std::string, ShippedModule>>;
  /// In a release build: gives \p module the small functions it calls out of the shipped IR
  /// of the stdlib modules at \p shippedPaths (their object files), so they inline.
  static auto importShippedDefinitions(llvm::Module& module,
                                       const std::vector<std::string>& shippedPaths) -> void;
  /// What programs may assume of the functions the object at \p objectPath defines
  /// (`ir::ShippedFacts`): a file beside it, written when it is built.
  [[nodiscard]] static auto factsPath(const std::string& objectPath) -> std::string;
  /// What is known of the functions of the objects at \p objectPaths.
  [[nodiscard]] static auto readFacts(const std::vector<std::string>& objectPaths)
      -> ir::ShippedFacts;
  static auto writeFacts(const std::string& objectPath, const ir::ShippedFacts& effects)
      -> void;
  /// The LLVM module of \p program, verified.
  [[nodiscard]] static auto emitVerified(const ir::Program& program, llvm::LLVMContext& context,
                                         const llvm::TargetMachine& machine,
                                         const EmitOptions& options)
      -> std::unique_ptr<llvm::Module>;
};

} // namespace lesma::backend
