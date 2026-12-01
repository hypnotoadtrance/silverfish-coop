#include "../../native/embedded_runtime/snapshot_compare_module.hpp"

extern "C" __declspec(dllexport) PyObject* PyInit__silverfish_snapshot_compare_v1()
{
    namespace snapshot = silverfish::snapshot_compare;
    return snapshot::bind(GetModuleHandleW(L"python314.dll")) ? snapshot::initialize() : nullptr;
}
