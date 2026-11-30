#pragma once

#include <string>
#include <utility>
#include <vector>

namespace SVF
{
class CallICFGNode;
class BaseObjVar;

/// Definitive byte initializers of immutable, local global integer arrays
/// whose elements occupy elementBytes bytes without padding.
/// Each entry pairs the base object with all its initialized bytes,
/// including zero bytes. Globals with unavailable contents are omitted.
std::vector<std::pair<const BaseObjVar*, std::string>> immutableObjectBytes(unsigned elementBytes);

namespace CallArgumentFacts
{
/// Bytes up to and including the first NUL in a definitive, immutable i8
/// array passed by its base address. Empty means no such string is known.
std::string constantString(const CallICFGNode* call, unsigned index);

/// Unqualified C basic type of a directly declared automatic integer.
/// Empty for missing, ambiguous or unsupported declaration metadata.
std::string declaredInteger(const CallICFGNode* call, unsigned index);
const BaseObjVar* localArgumentObject(const CallICFGNode* call, unsigned index);
/// A scalar stack object used only by simple local loads/stores and this call.
const BaseObjVar* privateArgumentObject(const CallICFGNode* call, unsigned index);

/// Fixed parameter count for a direct external C variadic declaration with
/// pointer fixed parameters and an i32 result; zero otherwise.
unsigned variadicPointerPrefix(const CallICFGNode* call);
std::string targetTriple(const CallICFGNode* call);
/// The module's wchar_t width in bytes, or zero if unavailable.
unsigned wideCharacterBytes(const CallICFGNode* call);

/// Name of the external pointer object directly loaded as an argument.
std::string loadedExternalPointer(const CallICFGNode* call, unsigned index);

/// In main, recognize local memory accesses, structurally equivalent calls,
/// and at most one other direct void callee with integer operands. A repeated
/// call or a CFG cycle containing this site sets mayRepeat.
bool localEntryContext(const CallICFGNode* call, std::string& otherCallee, unsigned& otherArity,
                       bool& mayRepeat);
}
}
