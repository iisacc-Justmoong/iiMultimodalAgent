#pragma once
#include <pybind11/pybind11.h>
namespace iiMultimodalAgent::python {
/// Bind persistent conversations to the same Engine and RuntimeMount as C++ hosts.
void bindSessions(pybind11::module_& module);
} // namespace iiMultimodalAgent::python
