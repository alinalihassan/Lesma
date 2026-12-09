#pragma once

#include <exception>

#include <sysexits.h>

#include "liblesma/Common/LesmaError.h"

namespace lesma {
class CodegenError : public LesmaErrorWithExitCode<EX_DATAERR> {
public:
  using LesmaErrorWithExitCode<EX_DATAERR>::LesmaErrorWithExitCode;
};

/** A module was typechecked without its function bodies (an object was expected to supply
 *  them: the stdlib's shipped objects, a cached object of one of the program's own modules) but
 *  has to be compiled from source: Driver::compileProgram starts over with every body checked.
 *  Not a LesmaError, so no import reports it. */
class FunctionBodiesNeeded : public std::exception {
public:
  [[nodiscard]] auto what() const noexcept -> const char* override {
    return "function bodies are needed";
  }
};
} // namespace lesma
