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
#elif defined(_WIN32)
LLD_HAS_DRIVER(coff)
#else
LLD_HAS_DRIVER(elf)
#endif

extern "C"
    __attribute__((visibility("default"))) auto lesmaLldLink(int argc, const char* const* argv)
        -> int {
  llvm::ArrayRef<const char*> const args(argv, static_cast<size_t>(argc));
#ifdef __APPLE__
  lld::Result const result =
      lld::lldMain(args, llvm::outs(), llvm::errs(), {{.f = lld::Darwin, .d = &lld::macho::link}});
#elif defined(_WIN32)
  lld::Result const result =
      lld::lldMain(args, llvm::outs(), llvm::errs(), {{.f = lld::WinLink, .d = &lld::coff::link}});
#else
  lld::Result const result =
      lld::lldMain(args, llvm::outs(), llvm::errs(), {{.f = lld::Gnu, .d = &lld::elf::link}});
#endif
  llvm::outs().flush();
  llvm::errs().flush();
  return result.retCode;
}
