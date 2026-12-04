#include <array>
#include <cstdint>
#include <cstring>

namespace
{
    std::array<void*, 64> incoming{};
    int available{}, released{}, result = 1;
    std::array<char, 4096> sent{};
    int sent_size{};
    std::uint64_t recipient{};
}

extern "C"
{
    __declspec(dllexport) void SF_SteamTestBatch(void** rows, int count)
    {
        available = count;
        released = 0;
        std::memcpy(incoming.data(), rows, count * sizeof(void*));
    }

    __declspec(dllexport) int SF_SteamTestReleased() { return released; }
    __declspec(dllexport) void SF_SteamTestSendResult(int value) { result = value; }
    __declspec(dllexport) int SF_SteamTestSentSize() { return sent_size; }
    __declspec(dllexport) const char* SF_SteamTestSentData() { return sent.data(); }
    __declspec(dllexport) std::uint64_t SF_SteamTestRecipient() { return recipient; }

    __declspec(dllexport) int SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel(
        void* instance, int channel, void** out, int capacity)
    {
        if (!instance || channel != 83 || capacity != 64) return 0;
        std::memcpy(out, incoming.data(), available * sizeof(void*));
        return available;
    }

    __declspec(dllexport) int SteamAPI_ISteamNetworkingMessages_SendMessageToUser(
        void* instance, const void* peer, const void* data, std::uint32_t size, int flags, int channel)
    {
        if (!instance || size > sent.size() || flags != 33 || channel != 83) return -1;
        std::memcpy(&recipient, static_cast<const char*>(peer) + 8, sizeof(recipient));
        std::memcpy(sent.data(), data, size);
        sent_size = static_cast<int>(size);
        return result;
    }

    __declspec(dllexport) void SteamAPI_SteamNetworkingIdentity_SetSteamID64(void* peer, std::uint64_t value)
    {
        std::memcpy(static_cast<char*>(peer) + 8, &value, sizeof(value));
    }

    __declspec(dllexport) std::uint64_t SteamAPI_SteamNetworkingIdentity_GetSteamID64(const void* peer)
    {
        std::uint64_t value{};
        std::memcpy(&value, static_cast<const char*>(peer) + 8, sizeof(value));
        return value;
    }

    __declspec(dllexport) std::int64_t SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp(void*) { return 100'000; }
    __declspec(dllexport) void SteamAPI_SteamNetworkingMessage_t_Release(void*) { ++released; }
}
