#pragma once

#include <Python.h>
#include <Windows.h>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>

namespace silverfish::steam_message
{
    constexpr auto module_name = "_silverfish_steam_messages_v1";
    constexpr auto capsule_name = "_silverfish_steam_messages_v1.Channel";
    constexpr int channel_id = 83, max_messages = 64, max_datagram = 4096;
    constexpr int unreliable_no_nagle = 1, restart_session = 32, result_ok = 1;

    // Steamworks SDK 1.62 Windows x64 layouts, as used by the Python fallback.
    struct Identity
    {
        std::int32_t kind, size;
        std::array<std::uint8_t, 128> data;
    };

    struct Message
    {
        const char* data;
        std::int32_t size;
        std::uint32_t connection;
        Identity peer;
        std::int64_t connection_user_data, received_at_us;
    };
    static_assert(sizeof(Identity) == 136 && offsetof(Message, peer) == 16);
    static_assert(offsetof(Message, received_at_us) == 160);

    struct Api
    {
        decltype(&PyCapsule_New) capsule_new{};
        decltype(&PyCapsule_GetPointer) capsule_pointer{};
        decltype(&PyLong_AsVoidPtr) pointer{};
        decltype(&PyLong_AsUnsignedLongLong) number{};
        decltype(&PyLong_FromUnsignedLongLong) integer{};
        decltype(&PyBytes_AsStringAndSize) bytes_data{};
        decltype(&PyBytes_FromStringAndSize) bytes_new{};
        decltype(&Py_GetConstantBorrowed) borrowed_constant{};
        decltype(&Py_GetConstant) constant{};
        decltype(&PyTuple_New) tuple{};
        decltype(&PyTuple_SetItem) tuple_set{};
        decltype(&PyList_New) list{};
        decltype(&PyList_Append) append{};
        decltype(&PyDict_GetItemString) dictionary_get{};
        decltype(&PyDict_SetItemString) dictionary_set{};
        decltype(&PyNumber_Add) add{};
        decltype(&Py_DecRef) release{};
        decltype(&PyErr_Occurred) error{};
        decltype(&PyErr_BadArgument) bad_argument{};
        decltype(&PyErr_NoMemory) no_memory{};
        decltype(&PyModule_Create2) module_create{};
    };
    inline Api api;

    template <typename T>
    inline bool resolve(HMODULE dll, T& slot, const char* name) noexcept
    {
        slot = std::bit_cast<T>(GetProcAddress(dll, name));
        return slot != nullptr;
    }

    inline bool bind(HMODULE python) noexcept
    {
        return resolve(python, api.capsule_new, "PyCapsule_New") && resolve(python, api.capsule_pointer, "PyCapsule_GetPointer") &&
            resolve(python, api.pointer, "PyLong_AsVoidPtr") && resolve(python, api.number, "PyLong_AsUnsignedLongLong") &&
            resolve(python, api.integer, "PyLong_FromUnsignedLongLong") && resolve(python, api.bytes_data, "PyBytes_AsStringAndSize") &&
            resolve(python, api.bytes_new, "PyBytes_FromStringAndSize") &&
            resolve(python, api.borrowed_constant, "Py_GetConstantBorrowed") && resolve(python, api.constant, "Py_GetConstant") &&
            resolve(python, api.tuple, "PyTuple_New") && resolve(python, api.tuple_set, "PyTuple_SetItem") &&
            resolve(python, api.list, "PyList_New") &&
            resolve(python, api.append, "PyList_Append") && resolve(python, api.dictionary_get, "PyDict_GetItemString") &&
            resolve(python, api.dictionary_set, "PyDict_SetItemString") && resolve(python, api.add, "PyNumber_Add") &&
            resolve(python, api.release, "Py_DecRef") && resolve(python, api.error, "PyErr_Occurred") &&
            resolve(python, api.bad_argument, "PyErr_BadArgument") && resolve(python, api.no_memory, "PyErr_NoMemory") &&
            resolve(python, api.module_create, "PyModule_Create2");
    }

    struct ReleaseObject
    {
        void operator()(PyObject* value) const noexcept { api.release(value); }
    };
    using Object = std::unique_ptr<PyObject, ReleaseObject>;

    struct Channel
    {
        HMODULE dll{};
        void* messages{};
        void* utilities{};
        DWORD thread = GetCurrentThreadId();
        int (*receive)(void*, int, Message**, int){};
        int (*send)(void*, Identity*, const void*, std::uint32_t, int, int){};
        void (*set_peer)(Identity*, std::uint64_t){};
        std::uint64_t (*get_peer)(const Identity*){};
        void (*release)(Message*){};
        std::int64_t (*clock)(void*){};

        ~Channel() { if (dll) FreeLibrary(dll); }
    };

    inline void destroy(PyObject* capsule) noexcept
    {
        delete static_cast<Channel*>(api.capsule_pointer(capsule, capsule_name));
    }

    inline PyObject* open(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        if (count != 3)
        {
            api.bad_argument();
            return nullptr;
        }
        auto* origin = api.pointer(args[0]);
        auto* messages = api.pointer(args[1]);
        auto* utilities = api.pointer(args[2]);
        if (api.error()) return nullptr;
        std::unique_ptr<Channel> channel{new (std::nothrow) Channel};
        if (!channel) return api.no_memory();
        channel->messages = messages;
        channel->utilities = utilities;
        if (!origin || !messages || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                static_cast<LPCWSTR>(origin), &channel->dll) || channel->dll != origin ||
            !resolve(channel->dll, channel->receive, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel") ||
            !resolve(channel->dll, channel->send, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser") ||
            !resolve(channel->dll, channel->set_peer, "SteamAPI_SteamNetworkingIdentity_SetSteamID64") ||
            !resolve(channel->dll, channel->get_peer, "SteamAPI_SteamNetworkingIdentity_GetSteamID64") ||
            !resolve(channel->dll, channel->release, "SteamAPI_SteamNetworkingMessage_t_Release"))
            return api.constant(Py_CONSTANT_NONE);
        if (utilities) resolve(channel->dll, channel->clock, "SteamAPI_ISteamNetworkingUtils_GetLocalTimestamp");
        auto* capsule = api.capsule_new(channel.get(), capsule_name, &destroy);
        if (capsule) channel.release();
        return capsule;
    }

    inline Channel* current(PyObject* capsule) noexcept
    {
        auto* channel = static_cast<Channel*>(api.capsule_pointer(capsule, capsule_name));
        if (!channel) return nullptr;
        if (channel->thread == GetCurrentThreadId()) return channel;
        api.bad_argument();
        return nullptr;
    }

    inline PyObject* send(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        if (count != 3)
        {
            api.bad_argument();
            return nullptr;
        }
        auto* channel = current(args[0]);
        if (!channel) return nullptr;
        const auto peer = api.number(args[1]);
        if (api.error()) return nullptr;
        char* data{};
        Py_ssize_t size{};
        if (api.bytes_data(args[2], &data, &size)) return nullptr;
        if (!peer || size <= 0 || size > max_datagram) return api.constant(Py_CONSTANT_FALSE);
        Identity identity{};
        channel->set_peer(&identity, peer);
        const auto result = channel->send(channel->messages, &identity, data, static_cast<std::uint32_t>(size),
            unreliable_no_nagle | restart_session, channel_id);
        return api.constant(result == result_ok ? Py_CONSTANT_TRUE : Py_CONSTANT_FALSE);
    }

    struct Batch
    {
        Channel& channel;
        std::array<Message*, max_messages> messages{};
        int size{};

        ~Batch()
        {
            const auto limit = size >= 0 && size <= max_messages ? size : max_messages;
            for (int index = 0; index < limit; ++index)
                if (messages[index]) channel.release(messages[index]);
        }
    };

    inline bool increment(PyObject* counters, const char* key, std::uint64_t amount) noexcept
    {
        if (!amount) return true;
        auto* previous = api.dictionary_get(counters, key);
        if (!previous)
        {
            api.bad_argument();
            return false;
        }
        const Object change{api.integer(amount)};
        const Object next{change ? api.add(previous, change.get()) : nullptr};
        return next && api.dictionary_set(counters, key, next.get()) == 0;
    }

    inline PyObject* receive(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        if (count != 2)
        {
            api.bad_argument();
            return nullptr;
        }
        auto* channel = current(args[0]);
        if (!channel) return nullptr;
        auto* counters = args[1];
        const bool measured = counters != api.borrowed_constant(Py_CONSTANT_NONE);
        Batch batch{*channel};
        using Timer = std::chrono::steady_clock;
        const auto start = measured ? Timer::now() : Timer::time_point{};
        batch.size = channel->receive(channel->messages, channel_id, batch.messages.data(), max_messages);
        if (measured)
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Timer::now() - start).count();
            if (!increment(counters, "sdk_receive_poll_elapsed_ns", elapsed) ||
                !increment(counters, "sdk_receive_polls", 1) ||
                !increment(counters, "sdk_receive_empty_polls", batch.size == 0))
                return nullptr;
        }

        Object packets{api.list(0)};
        if (!packets) return nullptr;
        const bool valid_batch = batch.size > 0 && batch.size <= max_messages;
        const auto observed = measured && valid_batch && channel->clock ? channel->clock(channel->utilities) : 0;
        std::uint64_t messages{}, bytes{}, filtered{}, filtered_bytes{}, samples{}, total_us{}, over5{}, over10{}, over20{};
        for (int index = 0; valid_batch && index < batch.size; ++index)
        {
            const auto* message = batch.messages[index];
            if (!message) continue;
            const auto size = message->size;
            if (size > 0)
            {
                ++messages;
                bytes += size;
            }
            const auto peer = message->data && size > 0 && size <= max_datagram ? channel->get_peer(&message->peer) : 0;
            if (!peer)
            {
                if (size > 0)
                {
                    ++filtered;
                    filtered_bytes += size;
                }
                continue;
            }
            Object row{api.tuple(2)}, user{api.integer(peer)}, data{api.bytes_new(message->data, size)};
            if (!row || !user || !data) return nullptr;
            if (api.tuple_set(row.get(), 0, user.release()) || api.tuple_set(row.get(), 1, data.release()) ||
                api.append(packets.get(), row.get())) return nullptr;
            if (0 < message->received_at_us && message->received_at_us <= observed)
            {
                const auto age = observed - message->received_at_us;
                ++samples;
                total_us += age;
                over5 += age > 5'000;
                over10 += age > 10'000;
                over20 += age > 20'000;
            }
        }
        if (measured && (!increment(counters, "sdk_receive_messages", messages) ||
            !increment(counters, "sdk_receive_bytes", bytes) ||
            !increment(counters, "sdk_receive_filtered_messages", filtered) ||
            !increment(counters, "sdk_receive_filtered_bytes", filtered_bytes) ||
            !increment(counters, "sdk_receive_queue_samples", samples) ||
            !increment(counters, "sdk_receive_queue_total_us", total_us) ||
            !increment(counters, "sdk_receive_queue_over_5ms", over5) ||
            !increment(counters, "sdk_receive_queue_over_10ms", over10) ||
            !increment(counters, "sdk_receive_queue_over_20ms", over20)))
            return nullptr;
        Object result{api.tuple(2)}, full{api.constant(batch.size == max_messages ? Py_CONSTANT_TRUE : Py_CONSTANT_FALSE)};
        if (!result || !full) return nullptr;
        if (api.tuple_set(result.get(), 0, packets.release()) || api.tuple_set(result.get(), 1, full.release()))
            return nullptr;
        return result.release();
    }

    inline PyObject* initialize() noexcept
    {
        static PyMethodDef methods[] = {
            {"open_channel", std::bit_cast<PyCFunction>(&open), METH_FASTCALL, nullptr},
            {"send", std::bit_cast<PyCFunction>(&send), METH_FASTCALL, nullptr},
            {"receive", std::bit_cast<PyCFunction>(&receive), METH_FASTCALL, nullptr},
            {nullptr, nullptr, 0, nullptr},
        };
        static PyModuleDef module{
            PyModuleDef_HEAD_INIT, module_name, nullptr, -1, methods, nullptr, nullptr, nullptr, nullptr,
        };
        return api.module_create(&module, PYTHON_API_VERSION);
    }
}
