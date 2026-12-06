// LLD entry point loaded on demand by `lesma compile`.
//
// LLD ships as shared libraries on some platforms (Homebrew), and those pull in a second, full
// libLLVM.dylib. Linking them into the compiler made every `lesma run` pay ~12ms of dyld work for a
// linker it never calls, so the compiler dlopens this module only when it has to link.

#include <llvm/ADT/ArrayRef.h>
#include <llvm/Support/raw_ostream.h>

#include <lld/Common/Driver.h>

#ifdef __APPLE__
LLD_HAS_DRIVER(macho)
#else
LLD_HAS_DRIVER(elf)
#endif
#ifdef LESMA_WASM_TARGET
LLD_HAS_DRIVER(wasm)
#endif

extern "C"
    __attribute__((visibility("default"))) auto lesmaLldLink(int argc, const char* const* argv)
        -> int {
  llvm::ArrayRef<const char*> const args(argv, static_cast<size_t>(argc));
  lld::Result const result = lld::lldMain(args, llvm::outs(), llvm::errs(),
                                          {
#ifdef __APPLE__
                                              {.f = lld::Darwin, .d = &lld::macho::link},
#else
                                              {.f = lld::Gnu, .d = &lld::elf::link},
#endif
#ifdef LESMA_WASM_TARGET
                                              {.f = lld::Wasm, .d = &lld::wasm::link},
#endif
                                          });
  llvm::outs().flush();
  llvm::errs().flush();
  return result.retCode;
}
