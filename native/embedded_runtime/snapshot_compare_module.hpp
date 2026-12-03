#pragma once

#include <Python.h>
#include <Windows.h>
#include <bit>
#include <memory>
#include <type_traits>
#include <utility>

namespace silverfish::snapshot_compare
{
    constexpr const char* module_name = "_silverfish_snapshot_compare_v1";

    struct Api
    {
        decltype(&PyDict_Size) dict_size{};
        decltype(&PyDict_Next) dict_next{};
        decltype(&PyDict_New) dict_new{};
        decltype(&PyDict_GetItemWithError) dict_get{};
        decltype(&PyDict_SetItem) dict_set{};
        decltype(&PyList_New) list_new{};
        decltype(&PyList_Append) list_append{};
        decltype(&PyList_Sort) list_sort{};
        decltype(&PySet_New) set_new{};
        decltype(&PySet_Size) set_size{};
        decltype(&PyTuple_New) tuple_new{};
        decltype(&PyUnicode_GetLength) text_length{};
        decltype(&PyUnicode_FindChar) text_find{};
        decltype(&PyUnicode_Substring) text_substring{};
        decltype(&PyObject_RichCompareBool) equal{};
        decltype(&Py_GetConstant) constant{};
        decltype(&Py_GetConstantBorrowed) borrowed_constant{};
        decltype(&PyErr_Occurred) error{};
        decltype(&PyErr_BadArgument) bad_argument{};
        decltype(&PyModule_Create2) module_create{};
        decltype(&Py_IncRef) retain{};
        decltype(&Py_DecRef) release{};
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
            load(api.dict_new, "PyDict_New") && load(api.dict_get, "PyDict_GetItemWithError") &&
            load(api.dict_set, "PyDict_SetItem") && load(api.list_new, "PyList_New") &&
            load(api.list_append, "PyList_Append") && load(api.list_sort, "PyList_Sort") &&
            load(api.set_new, "PySet_New") && load(api.set_size, "PySet_Size") &&
            load(api.tuple_new, "PyTuple_New") && load(api.error, "PyErr_Occurred") &&
            load(api.text_length, "PyUnicode_GetLength") && load(api.text_find, "PyUnicode_FindChar") &&
            load(api.text_substring, "PyUnicode_Substring") &&
            load(api.equal, "PyObject_RichCompareBool") && load(api.constant, "Py_GetConstant") &&
            load(api.borrowed_constant, "Py_GetConstantBorrowed") &&
            load(api.bad_argument, "PyErr_BadArgument") && load(api.module_create, "PyModule_Create2") &&
            load(api.retain, "Py_IncRef") && load(api.release, "Py_DecRef") &&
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

    inline bool has_string_keys(PyObject* dictionary) noexcept
    {
        Py_ssize_t position = 0;
        PyObject* key{};
        while (api.dict_next(dictionary, &position, &key, nullptr))
            if (Py_TYPE(key) != api.string) return false;
        return true;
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
                    if (key == Result::error) return key;
                    if (key == Result::different)
                    {
                        // The ordered prefix already matched. Look up the remaining
                        // keys without dispatching equality on custom objects.
                        if (!has_string_keys(right)) return Result::use_python;
                        do
                        {
                            if (Py_TYPE(left_key) != api.string) return Result::use_python;
                            right_value = api.dict_get(right, left_key);
                            if (!right_value) return api.error() ? Result::error : Result::different;
                            const auto value = compare(left_value, right_value, depth + 1);
                            if (value != Result::same) return value;
                        } while (api.dict_next(left, &left_pos, &left_key, &left_value));
                        return Result::same;
                    }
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

    struct Release
    {
        void operator()(PyObject* value) const noexcept { api.release(value); }
    };
    using Owned = std::unique_ptr<PyObject, Release>;

    inline PyObject* copy_wire_value(PyObject* value, PyObject* none, unsigned depth, bool& supported) noexcept
    {
        const auto* type = Py_TYPE(value);
        if (type == api.string || type == api.integer || type == api.floating || type == api.boolean || value == none)
        {
            api.retain(value);
            return value;
        }
        if (depth == 64)
        {
            supported = false;
            return nullptr;
        }
        if (type == api.dictionary)
        {
            Owned result(api.dict_new());
            if (!result) return nullptr;
            Py_ssize_t position = 0;
            PyObject *key{}, *child{};
            while (api.dict_next(value, &position, &key, &child))
            {
                if (Py_TYPE(key) != api.string)
                {
                    supported = false;
                    return nullptr;
                }
                Owned copy(copy_wire_value(child, none, depth + 1, supported));
                if (!copy || api.dict_set(result.get(), key, copy.get()) < 0) return nullptr;
            }
            return result.release();
        }
        if (type == api.list || type == api.tuple)
        {
            const bool list = type == api.list;
            const auto length = list ? PyList_GET_SIZE(value) : PyTuple_GET_SIZE(value);
            Owned result(list ? api.list_new(length) : api.tuple_new(length));
            if (!result) return nullptr;
            for (Py_ssize_t i = 0; i < length; ++i)
            {
                auto* child = list ? PyList_GET_ITEM(value, i) : PyTuple_GET_ITEM(value, i);
                auto* copy = copy_wire_value(child, none, depth + 1, supported);
                if (!copy) return nullptr;
                if (list) PyList_SET_ITEM(result.get(), i, copy);
                else PyTuple_SET_ITEM(result.get(), i, copy);
            }
            return result.release();
        }
        supported = false;
        return nullptr;
    }

    inline PyObject* copy_frame(PyObject*, PyObject* value) noexcept
    {
        bool supported = true;
        auto* result = copy_wire_value(value, api.borrowed_constant(Py_CONSTANT_NONE), 0, supported);
        return supported ? result : api.constant(Py_CONSTANT_NONE);
    }

    inline PyObject* valid_patch(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        if (count != 3)
        {
            api.bad_argument();
            return nullptr;
        }
        auto* previous = args[0];
        auto* changed = args[1];
        auto* removed = args[2];
        if (Py_TYPE(previous) != api.dictionary || Py_TYPE(changed) != api.dictionary ||
            Py_TYPE(removed) != api.list || !has_string_keys(changed))
            return api.constant(Py_CONSTANT_NONE);

        const auto length = PyList_GET_SIZE(removed);
        if (length == 0) return api.constant(Py_CONSTANT_TRUE);
        // Preserve Python semantics for objects with custom equality or iteration.
        if (!has_string_keys(previous)) return api.constant(Py_CONSTANT_NONE);
        for (Py_ssize_t index = 0; index < length; ++index)
            if (Py_TYPE(PyList_GET_ITEM(removed, index)) != api.string)
                return api.constant(Py_CONSTANT_NONE);

        if (length > 1)
        {
            Owned unique(api.set_new(removed));
            if (!unique) return nullptr;
            const auto size = api.set_size(unique.get());
            if (size < 0) return nullptr;
            if (size != length) return api.constant(Py_CONSTANT_FALSE);
        }
        for (Py_ssize_t index = 0; index < length; ++index)
        {
            auto* key = PyList_GET_ITEM(removed, index);
            if (!api.dict_get(previous, key))
                return api.error() ? nullptr : api.constant(Py_CONSTANT_FALSE);
            if (api.dict_get(changed, key)) return api.constant(Py_CONSTANT_FALSE);
            if (api.error()) return nullptr;
        }
        return api.constant(Py_CONSTANT_TRUE);
    }

    inline PyObject* difference(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        if (count != 2)
        {
            api.bad_argument();
            return nullptr;
        }
        auto* before = args[0];
        auto* after = args[1];
        // Only exact string keys can be looked up without dispatching custom equality.
        if (Py_TYPE(before) != api.dictionary || Py_TYPE(after) != api.dictionary ||
            !has_string_keys(before) || !has_string_keys(after))
            return api.constant(Py_CONSTANT_NONE);

        Owned changed(api.dict_new());
        if (!changed) return nullptr;
        Py_ssize_t position = 0;
        PyObject *key{}, *value{};
        while (api.dict_next(after, &position, &key, &value))
        {
            auto* previous = api.dict_get(before, key);
            if (!previous && api.error()) return nullptr;
            const auto result = previous ? compare(previous, value, 0) : Result::different;
            if (result == Result::use_python) return api.constant(Py_CONSTANT_NONE);
            if (result == Result::error) return nullptr;
            if (result == Result::different && api.dict_set(changed.get(), key, value) < 0) return nullptr;
        }

        Owned removed(api.list_new(0));
        if (!removed) return nullptr;
        position = 0;
        while (api.dict_next(before, &position, &key, nullptr))
        {
            if (api.dict_get(after, key)) continue;
            if (api.error() || api.list_append(removed.get(), key) < 0) return nullptr;
        }
        if (api.list_sort(removed.get()) < 0) return nullptr;
        auto* result = api.tuple_new(2);
        if (!result) return nullptr;
        PyTuple_SET_ITEM(result, 0, changed.release());
        PyTuple_SET_ITEM(result, 1, removed.release());
        return result;
    }

    inline PyObject* roster_members(PyObject*, PyObject* const* args, Py_ssize_t count) noexcept
    {
        auto* none = api.borrowed_constant(Py_CONSTANT_NONE);
        if (count != 2 || (args[1] != none && Py_TYPE(args[1]) != api.boolean))
        {
            api.bad_argument();
            return nullptr;
        }
        auto* rows = args[0];
        // The wire limits also bound allocations when validating an incoming patch.
        constexpr Py_ssize_t max_rows = 512, max_row_length = 384;
        if (Py_TYPE(rows) != api.list || PyList_GET_SIZE(rows) > max_rows)
            return api.constant(Py_CONSTANT_NONE);
        const bool split = args[1] != none;
        const int direction = args[1] == api.borrowed_constant(Py_CONSTANT_TRUE) ? 1 : -1;
        Owned result(api.dict_new());
        if (!result) return nullptr;
        Owned previous;
        for (Py_ssize_t index = 0; index < PyList_GET_SIZE(rows); ++index)
        {
            auto* row = PyList_GET_ITEM(rows, index);
            if (Py_TYPE(row) != api.string) return api.constant(Py_CONSTANT_NONE);
            const auto length = api.text_length(row);
            if (length < 0) return nullptr;
            if (!length || length > max_row_length) return api.constant(Py_CONSTANT_NONE);
            Owned identity;
            if (split)
            {
                const auto colon = api.text_find(row, ':', 0, length, direction);
                if (colon < -1) return nullptr;
                if (colon <= 0 || colon == length - 1) return api.constant(Py_CONSTANT_NONE);
                identity.reset(api.text_substring(row, 0, colon));
                if (!identity) return nullptr;
            }
            else
            {
                api.retain(row);
                identity.reset(row);
            }
            if (previous)
            {
                const int ordered = api.equal(previous.get(), identity.get(), Py_LT);
                if (ordered < 0) return nullptr;
                if (!ordered) return api.constant(Py_CONSTANT_NONE);
            }
            if (api.dict_set(result.get(), identity.get(), row) < 0) return nullptr;
            previous = std::move(identity);
        }
        return result.release();
    }

    inline PyObject* initialize() noexcept
    {
        static PyMethodDef methods[] = {
            {"same_value", std::bit_cast<PyCFunction>(&same_value), METH_FASTCALL, nullptr},
            {"copy_frame", &copy_frame, METH_O, nullptr},
            {"difference", std::bit_cast<PyCFunction>(&difference), METH_FASTCALL, nullptr},
            {"valid_patch", std::bit_cast<PyCFunction>(&valid_patch), METH_FASTCALL, nullptr},
            {"roster_members", std::bit_cast<PyCFunction>(&roster_members), METH_FASTCALL, nullptr},
            {nullptr, nullptr, 0, nullptr},
        };
        static PyModuleDef module = {
            PyModuleDef_HEAD_INIT, module_name, nullptr, -1, methods, nullptr, nullptr, nullptr, nullptr,
        };
        return api.module_create(&module, PYTHON_API_VERSION);
    }
}
