#pragma once

#include "../game_datagram.hpp"

#include <Python.h>
#include <Windows.h>
#include <array>
#include <bit>
#include <memory>
#include <type_traits>

namespace silverfish::game_datagram
{
    namespace python
    {
        constexpr const char* module_name = "_silverfish_game_datagram_v1";
        constexpr const char* capsule_name = "_silverfish_game_datagram_v1.Reassembler";

        struct Api
        {
            decltype(&PyCapsule_New) capsule_new{};
            decltype(&PyCapsule_GetPointer) capsule_pointer{};
            decltype(&PyBytes_AsStringAndSize) bytes_data{};
            decltype(&PyBytes_FromStringAndSize) bytes_new{};
            decltype(&PyFloat_AsDouble) number{};
            decltype(&PyLong_FromUnsignedLong) integer{};
            decltype(&PyLong_AsUnsignedLong) unsigned_long{};
            decltype(&Py_GetConstant) constant{};
            decltype(&PyTuple_New) tuple{};
            decltype(&Py_DecRef) release{};
            decltype(&PyErr_Occurred) error{};
            decltype(&PyErr_BadArgument) bad_argument{};
            decltype(&PyErr_NoMemory) no_memory{};
            decltype(&PyModule_Create2) module_create{};
        };

        inline Api api;

        inline bool bind(HMODULE interpreter) noexcept
        {
            const auto load = [interpreter](auto& slot, const char* name) {
                slot = std::bit_cast<std::remove_reference_t<decltype(slot)>>(GetProcAddress(interpreter, name));
                return slot != nullptr;
            };
            return load(api.capsule_new, "PyCapsule_New") && load(api.capsule_pointer, "PyCapsule_GetPointer") &&
                load(api.bytes_data, "PyBytes_AsStringAndSize") && load(api.bytes_new, "PyBytes_FromStringAndSize") &&
                load(api.number, "PyFloat_AsDouble") && load(api.integer, "PyLong_FromUnsignedLong") &&
                load(api.unsigned_long, "PyLong_AsUnsignedLong") &&
                load(api.constant, "Py_GetConstant") && load(api.tuple, "PyTuple_New") &&
                load(api.release, "Py_DecRef") && load(api.error, "PyErr_Occurred") &&
                load(api.bad_argument, "PyErr_BadArgument") && load(api.no_memory, "PyErr_NoMemory") &&
                load(api.module_create, "PyModule_Create2");
        }

        struct Receiver
        {
            Reassembler assembler;
            std::array<std::uint8_t, max_packet_size> output;
        };

        inline void destroy(PyObject* capsule) noexcept
        {
            delete static_cast<Receiver*>(api.capsule_pointer(capsule, capsule_name));
        }

        inline PyObject* open(PyObject*, PyObject*) noexcept
        {
            try
            {
                std::unique_ptr<Receiver> receiver{new Receiver};
                auto* capsule = api.capsule_new(receiver.get(), capsule_name, &destroy);
                if (capsule) receiver.release();
                return capsule;
            }
            catch (const std::bad_alloc&)
            {
                return api.no_memory();
            }
        }

        inline PyObject* receive(PyObject*, PyObject* const* args, Py_ssize_t nargs) noexcept
        {
            if (nargs != 3)
            {
                api.bad_argument();
                return nullptr;
            }
            auto* receiver = static_cast<Receiver*>(api.capsule_pointer(args[0], capsule_name));
            if (!receiver) return nullptr;
            char* bytes{};
            Py_ssize_t size{};
            if (api.bytes_data(args[1], &bytes, &size) != 0) return nullptr;
            const auto now = api.number(args[2]);
            if (now == -1.0 && api.error()) return nullptr;

            const auto receipt = receiver->assembler.receive(
                {reinterpret_cast<const std::uint8_t*>(bytes), static_cast<std::size_t>(size)}, now, receiver->output);
            auto* result = api.tuple(5);
            if (!result) return nullptr;
            const std::array values{
                api.integer(static_cast<std::uint32_t>(receipt.result)),
                receipt.size ? api.bytes_new(reinterpret_cast<const char*>(receiver->output.data()), receipt.size)
                             : api.constant(Py_CONSTANT_NONE),
                api.integer(receipt.wire_bytes), api.integer(receipt.expired), api.integer(receipt.pending),
            };
            bool complete = true;
            for (std::size_t index = 0; index < values.size(); ++index)
            {
                if (values[index]) PyTuple_SET_ITEM(result, index, values[index]);
                else complete = false;
            }
            if (complete) return result;
            api.release(result);
            return nullptr;
        }

        inline PyObject* fragment(PyObject*, PyObject* const* args, Py_ssize_t nargs) noexcept
        {
            if (nargs != 3)
            {
                api.bad_argument();
                return nullptr;
            }
            const auto packet_id = api.unsigned_long(args[0]);
            if (api.error()) return nullptr;
            char* bytes{};
            Py_ssize_t length{};
            if (api.bytes_data(args[1], &bytes, &length) != 0) return nullptr;
            const auto flag = api.unsigned_long(args[2]);
            if (api.error()) return nullptr;
            if (length <= 0 || static_cast<std::size_t>(length) > max_packet_size ||
                (flag != 0 && flag != compression_flag))
            {
                api.bad_argument();
                return nullptr;
            }
            static_assert(sizeof(packet_id) == sizeof(std::uint32_t));
            const auto size = static_cast<std::size_t>(length);
            const auto count = (size + fragment_size - 1) / fragment_size;
            auto* result = api.tuple(count);
            if (!result) return nullptr;
            for (std::size_t index = 0; index < count; ++index)
            {
                const auto offset = index * fragment_size;
                const auto payload_size = std::min(fragment_size, size - offset);
                auto* frame = api.bytes_new(nullptr, header_size + payload_size);
                char* output{};
                Py_ssize_t output_size{};
                if (!frame || api.bytes_data(frame, &output, &output_size) != 0)
                {
                    if (frame) api.release(frame);
                    api.release(result);
                    return nullptr;
                }
                write_header(reinterpret_cast<std::uint8_t*>(output), packet_id, static_cast<std::uint16_t>(size),
                             static_cast<std::uint16_t>(index | flag));
                std::memcpy(output + header_size, bytes + offset, payload_size);
                PyTuple_SET_ITEM(result, index, frame);
            }
            return result;
        }

        inline PyObject* initialize() noexcept
        {
            static PyMethodDef methods[] = {
                {"open_receiver", &open, METH_NOARGS, nullptr},
                {"receive", std::bit_cast<PyCFunction>(&receive), METH_FASTCALL, nullptr},
                {"fragment", std::bit_cast<PyCFunction>(&fragment), METH_FASTCALL, nullptr},
                {nullptr, nullptr, 0, nullptr},
            };
            static PyModuleDef module = {
                PyModuleDef_HEAD_INIT, module_name, nullptr, -1, methods, nullptr, nullptr, nullptr, nullptr,
            };
            return api.module_create(&module, PYTHON_API_VERSION);
        }
    }
}
