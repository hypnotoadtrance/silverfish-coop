#include "../../native/embedded_runtime/steam_message_module.hpp"

extern "C" __declspec(dllexport) PyObject* PyInit__silverfish_steam_messages_v1()
{
    namespace steam = silverfish::steam_message;
    return steam::bind(GetModuleHandleW(L"python314.dll")) ? steam::initialize() : nullptr;
}
