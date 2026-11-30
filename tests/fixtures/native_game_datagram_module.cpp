#include "../../native/embedded_runtime/game_datagram_module.hpp"

extern "C" __declspec(dllexport) PyObject* PyInit__silverfish_game_datagram_v1()
{
    namespace codec = silverfish::game_datagram::python;
    return codec::bind(GetModuleHandleW(L"python314.dll")) ? codec::initialize() : nullptr;
}
