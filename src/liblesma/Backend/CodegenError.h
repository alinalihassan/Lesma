#pragma once

#include <exception>

#include <sysexits.h>

#include "liblesma/Common/LesmaError.h"

namespace lesma {
class CodegenError : public LesmaErrorWithExitCode<EX_DATAERR> {
public:
  using LesmaErrorWithExitCode<EX_DATAERR>::LesmaErrorWithExitCode;
};

/** A stdlib module was typechecked without its function bodies (the stdlib's shipped objects
 *  were expected to supply them) but has to be compiled from source: Driver::compileProgram
 *  starts over with the bodies checked. Not a LesmaError, so no import reports it. */
class StdlibFunctionBodiesNeeded : public std::exception {
public:
  [[nodiscard]] auto what() const noexcept -> const char* override {
    return "stdlib function bodies are needed";
  }
};
} // namespace lesma
