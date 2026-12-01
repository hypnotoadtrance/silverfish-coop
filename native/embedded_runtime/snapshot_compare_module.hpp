#pragma once

#include <Python.h>
#include <Windows.h>
#include <bit>
#include <type_traits>

namespace silverfish::snapshot_compare
{
    constexpr const char* module_name = "_silverfish_snapshot_compare_v1";

    struct Api
    {
        decltype(&PyDict_Size) dict_size{};
        decltype(&PyDict_Next) dict_next{};
        decltype(&PyObject_RichCompareBool) equal{};
        decltype(&Py_GetConstant) constant{};
        decltype(&PyErr_BadArgument) bad_argument{};
        decltype(&PyModule_Create2) module_create{};
        PyTypeObject* dictionary{};
        PyTypeObject* list{};
        PyTypeObject* tuple{};
        PyTypeObject* string{};
        PyTypeObject* integer{};
        PyTypeObject* floating{};
        PyTypeObject* boolean{};
    };

    inline Api api;

    inline bool bind(HMODULE interpreter) noexcept
    {
        const auto load = [interpreter](auto& slot, const char* name) {
            slot = std::bit_cast<std::remove_reference_t<decltype(slot)>>(GetProcAddress(interpreter, name));
            return slot != nullptr;
        };
        return load(api.dict_size, "PyDict_Size") && load(api.dict_next, "PyDict_Next") &&
            load(api.equal, "PyObject_RichCompareBool") && load(api.constant, "Py_GetConstant") &&
            load(api.bad_argument, "PyErr_BadArgument") && load(api.module_create, "PyModule_Create2") &&
            load(api.dictionary, "PyDict_Type") && load(api.list, "PyList_Type") && load(api.tuple, "PyTuple_Type") &&
            load(api.string, "PyUnicode_Type") && load(api.integer, "PyLong_Type") &&
            load(api.floating, "PyFloat_Type") && load(api.boolean, "PyBool_Type");
    }

    enum class Result { different, same, use_python, error };

    inline Result scalar_equal(PyObject* left, PyObject* right) noexcept
    {
        const int result = api.equal(left, right, Py_EQ);
        if (result < 0) return Result::error;
        return result ? Result::same : Result::different;
    }

    inline Result compare(PyObject* left, PyObject* right, unsigned depth) noexcept
    {
        if (left == right) return Result::same;
        const auto* type = Py_TYPE(left);
        if (type != Py_TYPE(right)) return Result::different;
        if (depth == 64) return Result::use_python;

        if (type == api.dictionary)
        {
            if (api.dict_size(left) != api.dict_size(right)) return Result::different;
            Py_ssize_t left_pos = 0, right_pos = 0;
            PyObject *left_key{}, *right_key{}, *left_value{}, *right_value{};
            while (api.dict_next(left, &left_pos, &left_key, &left_value))
            {
                if (!api.dict_next(right, &right_pos, &right_key, &right_value) ||
                    Py_TYPE(left_key) != api.string || Py_TYPE(right_key) != api.string)
                    return Result::use_python;
                if (left_key != right_key)
                {
                    const auto key = scalar_equal(left_key, right_key);
                    // Use the established unordered comparison when key order differs.
                    if (key == Result::different) return Result::use_python;
                    if (key == Result::error) return key;
                }
                const auto value = compare(left_value, right_value, depth + 1);
                if (value != Result::same) return value;
            }
            return Result::same;
        }

        if (type == api.list || type == api.tuple)
        {
            const bool list = type == api.list;
            const auto length = list ? PyList_GET_SIZE(left) : PyTuple_GET_SIZE(left);
            if (length != (list ? PyList_GET_SIZE(right) : PyTuple_GET_SIZE(right))) return Result::different;
            for (Py_ssize_t i = 0; i < length; ++i)
            {
                const auto value = compare(list ? PyList_GET_ITEM(left, i) : PyTuple_GET_ITEM(left, i),
                    list ? PyList_GET_ITEM(right, i) : PyTuple_GET_ITEM(right, i), depth + 1);
                if (value != Result::same) return value;
            }
            return Result::same;
        }

        if (type == api.string || type == api.integer || type == api.floating || type == api.boolean)
            return scalar_equal(left, right);
        return Result::use_python;
    }

    inline PyObject* same_value(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        if (count != 2)
        {
            api.bad_argument();
            return nullptr;
        }
        switch (compare(args[0], args[1], 0))
        {
        case Result::same: return api.constant(Py_CONSTANT_TRUE);
        case Result::different: return api.constant(Py_CONSTANT_FALSE);
        case Result::use_python: return api.constant(Py_CONSTANT_NONE);
        case Result::error: return nullptr;
        }
        return nullptr;
    }

    inline PyObject* initialize() noexcept
    {
        static PyMethodDef methods[] = {
            {"same_value", std::bit_cast<PyCFunction>(&same_value), METH_FASTCALL, nullptr},
            {nullptr, nullptr, 0, nullptr},
        };
        static PyModuleDef module = {
            PyModuleDef_HEAD_INIT, module_name, nullptr, -1, methods, nullptr, nullptr, nullptr, nullptr,
        };
        return api.module_create(&module, PYTHON_API_VERSION);
    }
}
