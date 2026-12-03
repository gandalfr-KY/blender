// SPDX-FileCopyrightText: 2026 Blender Authors
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bl_io_accel.hh"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "BLI_vector.hh"

namespace {

struct PyDecref {
  void operator()(PyObject *object) const
  {
    Py_DECREF(object);
  }
};

using PyRef = std::unique_ptr<PyObject, PyDecref>;

struct RecursionGuard {
  const bool entered = Py_EnterRecursiveCall(" while serializing I/O data") == 0;

  ~RecursionGuard()
  {
    if (entered) {
      Py_LeaveRecursiveCall();
    }
  }
};

struct ModuleState {
  PyObject *id;
  PyObject *props;
  PyObject *props_type;
  PyObject *elems;
  PyObject *extras;
  PyObject *items;
  PyObject *dict_attr;
};

/* Scalars and array headers are stored inline in their on-disk byte order. */
struct FBXProp {
  uint8_t tag;
  uint8_t size;
  char data[12];
  PyObject *payload = nullptr;
};

struct FBXElemObject {
  PyObject_HEAD
  std::string id;
  blender::Vector<FBXProp> props;
  blender::Vector<PyObject *> children;
  PyObject *prop_list;
  PyObject *tags;
  PyObject *child_list;
  bool writing;
};

PyTypeObject FBXElemType = {PyVarObject_HEAD_INIT(nullptr, 0)};

bool fbx_elem_can_edit(const FBXElemObject &elem)
{
  if (elem.writing) {
    PyErr_SetString(PyExc_RuntimeError, "Cannot modify an FBX element during serialization");
    return false;
  }
  return true;
}

struct FBXWriteGuard {
  FBXElemObject &elem;

  explicit FBXWriteGuard(FBXElemObject &elem) : elem(elem)
  {
    elem.writing = true;
  }

  ~FBXWriteGuard()
  {
    elem.writing = false;
  }
};

void fbx_store_le(char *dst, uint64_t value, int size)
{
  for (int i = 0; i < size; i++, value >>= 8) {
    dst[i] = char(value);
  }
}

/* Large arrays may hold a one-slot result list owned jointly with the compression worker. */
PyObject *fbx_prop_payload(const FBXProp &prop)
{
  if (!prop.payload || PyBytes_Check(prop.payload)) {
    return prop.payload;
  }
  PyObject *result = PyList_GET_SIZE(prop.payload) == 1 ? PyList_GET_ITEM(prop.payload, 0) :
                                                          nullptr;
  if (!result || !PyBytes_Check(result)) {
    PyErr_SetString(PyExc_RuntimeError, "FBX array compression has not completed");
    return nullptr;
  }
  return result;
}

PyObject *fbx_prop_bytes(const FBXProp &prop)
{
  PyObject *payload = fbx_prop_payload(prop);
  if (prop.payload && !payload) {
    return nullptr;
  }
  const Py_ssize_t payload_size = payload ? PyBytes_GET_SIZE(payload) : 0;
  PyObject *result = PyBytes_FromStringAndSize(nullptr, prop.size + payload_size);
  if (result) {
    char *dst = PyBytes_AS_STRING(result);
    memcpy(dst, prop.data, prop.size);
    if (payload_size) {
      memcpy(dst + prop.size, PyBytes_AS_STRING(payload), payload_size);
    }
  }
  return result;
}

int fbx_elem_traverse(PyObject *object, visitproc visit, void *arg)
{
  auto &elem = *reinterpret_cast<FBXElemObject *>(object);
  Py_VISIT(elem.prop_list);
  Py_VISIT(elem.tags);
  Py_VISIT(elem.child_list);
  for (const FBXProp &prop : elem.props) {
    Py_VISIT(prop.payload);
  }
  for (PyObject *child : elem.children) {
    Py_VISIT(child);
  }
  return 0;
}

int fbx_elem_clear(PyObject *object)
{
  auto &elem = *reinterpret_cast<FBXElemObject *>(object);
  Py_CLEAR(elem.prop_list);
  Py_CLEAR(elem.tags);
  Py_CLEAR(elem.child_list);
  auto children = std::move(elem.children);
  for (PyObject *child : children) {
    Py_DECREF(child);
  }
  auto props = std::move(elem.props);
  elem.props.clear();
  for (const FBXProp &prop : props) {
    Py_XDECREF(prop.payload);
  }
  return 0;
}

void fbx_elem_dealloc(PyObject *object)
{
  PyObject_GC_UnTrack(object);
  Py_TRASHCAN_BEGIN(object, fbx_elem_dealloc) fbx_elem_clear(object);
  auto &elem = *reinterpret_cast<FBXElemObject *>(object);
  std::destroy_at(&elem.children);
  std::destroy_at(&elem.props);
  std::destroy_at(&elem.id);
  Py_TYPE(object)->tp_free(object);
  Py_TRASHCAN_END
}

bool fbx_id_view(PyObject *id, const char *&data, Py_ssize_t &size)
{
  if (PyBytes_Check(id)) {
    data = PyBytes_AS_STRING(id);
    size = PyBytes_GET_SIZE(id);
  }
  else if (PyUnicode_Check(id)) {
    data = PyUnicode_AsUTF8AndSize(id, &size);
    if (!data) {
      return false;
    }
  }
  else {
    PyErr_SetString(PyExc_TypeError, "FBX id must be bytes or str");
    return false;
  }
  if (size > 255) {
    PyErr_SetString(PyExc_ValueError, "FBX id exceeds 255 bytes");
    return false;
  }
  return true;
}

PyObject *fbx_elem_create(PyTypeObject *type, const char *data, Py_ssize_t size)
{
  auto *elem = reinterpret_cast<FBXElemObject *>(type->tp_alloc(type, 0));
  if (!elem) {
    return nullptr;
  }
  new (&elem->id) std::string();
  new (&elem->props) blender::Vector<FBXProp>();
  new (&elem->children) blender::Vector<PyObject *>();
  PyRef object(reinterpret_cast<PyObject *>(elem));
  try {
    elem->id.assign(data, size);
  }
  catch (const std::bad_alloc &) {
    return PyErr_NoMemory();
  }
  return object.release();
}

bool fbx_attach(PyObject *parent, PyObject *child)
{
  if (parent == Py_None) {
    return true;
  }
  if (Py_IS_TYPE(parent, &FBXElemType)) {
    auto &elem = *reinterpret_cast<FBXElemObject *>(parent);
    if (!fbx_elem_can_edit(elem)) {
      return false;
    }
    if (!elem.child_list) {
      try {
        elem.children.append(child);
      }
      catch (const std::bad_alloc &) {
        PyErr_NoMemory();
        return false;
      }
      Py_INCREF(child);
      return true;
    }
    return PyList_Append(elem.child_list, child) == 0;
  }
  const PyRef children(PyObject_GetAttrString(parent, "elems"));
  return children && PyList_Append(children.get(), child) == 0;
}

PyObject *fbx_elem_new(PyTypeObject *type, PyObject *args, PyObject *kwargs)
{
  static const char *keywords[] = {"id", "parent", nullptr};
  PyObject *id;
  PyObject *parent = Py_None;
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|O:FBXElem", keywords, &id, &parent)) {
    return nullptr;
  }
  const char *data;
  Py_ssize_t size;
  if (!fbx_id_view(id, data, size)) {
    return nullptr;
  }
  PyRef object(fbx_elem_create(type, data, size));
  return object && fbx_attach(parent, object.get()) ? object.release() : nullptr;
}

PyObject *fbx_elem_get_id(PyObject *object, void *)
{
  const auto &id = reinterpret_cast<FBXElemObject *>(object)->id;
  return PyBytes_FromStringAndSize(id.data(), id.size());
}

int fbx_elem_set_id(PyObject *object, PyObject *value, void *)
{
  const char *data;
  Py_ssize_t size;
  if (!value) {
    PyErr_SetString(PyExc_AttributeError, "Cannot delete FBX id");
    return -1;
  }
  if (!fbx_id_view(value, data, size)) {
    return -1;
  }
  try {
    auto &elem = *reinterpret_cast<FBXElemObject *>(object);
    if (!fbx_elem_can_edit(elem)) {
      return -1;
    }
    elem.id.assign(data, size);
    return 0;
  }
  catch (const std::bad_alloc &) {
    PyErr_NoMemory();
    return -1;
  }
}

bool fbx_materialize_props(FBXElemObject &elem)
{
  if (elem.prop_list) {
    return true;
  }
  PyRef props(PyList_New(elem.props.size()));
  PyRef tags(PyByteArray_FromStringAndSize(nullptr, elem.props.size()));
  if (!props || !tags) {
    return false;
  }
  for (int64_t i = 0; i < elem.props.size(); i++) {
    const FBXProp &prop = elem.props[i];
    PyObject *data = fbx_prop_bytes(prop);
    if (!data) {
      return false;
    }
    PyList_SET_ITEM(props.get(), i, data);
    PyByteArray_AS_STRING(tags.get())[i] = char(prop.tag);
  }
  elem.prop_list = props.release();
  elem.tags = tags.release();
  auto native_props = std::move(elem.props);
  elem.props.clear();
  for (const FBXProp &prop : native_props) {
    Py_XDECREF(prop.payload);
  }
  return true;
}

enum class FBXAttribute { Props, Tags, Children };

template<FBXAttribute Attribute> PyObject *fbx_elem_get(PyObject *object, void *)
{
  auto &elem = *reinterpret_cast<FBXElemObject *>(object);
  if (!fbx_elem_can_edit(elem)) {
    return nullptr;
  }
  if constexpr (Attribute == FBXAttribute::Children) {
    if (!elem.child_list) {
      elem.child_list = PyList_New(elem.children.size());
      if (!elem.child_list) {
        return nullptr;
      }
      for (int64_t i = 0; i < elem.children.size(); i++) {
        PyList_SET_ITEM(elem.child_list, i, elem.children[i]);
      }
      elem.children.clear();
    }
    return Py_NewRef(elem.child_list);
  }
  else {
    if (!fbx_materialize_props(elem)) {
      return nullptr;
    }
    return Py_NewRef(Attribute == FBXAttribute::Props ? elem.prop_list : elem.tags);
  }
}

template<FBXAttribute Attribute> int fbx_elem_set(PyObject *object, PyObject *value, void *)
{
  constexpr bool is_tags = Attribute == FBXAttribute::Tags;
  if (!value || !(is_tags ? PyByteArray_CheckExact(value) : PyList_CheckExact(value))) {
    PyErr_SetString(PyExc_TypeError, is_tags ? "Expected a bytearray" : "Expected a list");
    return -1;
  }
  const PyRef current(fbx_elem_get<Attribute>(object, nullptr));
  if (!current) {
    return -1;
  }
  auto &elem = *reinterpret_cast<FBXElemObject *>(object);
  PyObject *&slot = Attribute == FBXAttribute::Children ? elem.child_list :
                    is_tags                             ? elem.tags :
                                                          elem.prop_list;
  Py_SETREF(slot, Py_NewRef(value));
  return 0;
}

bool fbx_append_prop(FBXElemObject &elem, const FBXProp &prop)
{
  if (!fbx_elem_can_edit(elem)) {
    return false;
  }
  if (elem.prop_list) {
    const PyRef data(fbx_prop_bytes(prop));
    if (!data) {
      return false;
    }
    const Py_ssize_t size = PyByteArray_GET_SIZE(elem.tags);
    if (PyByteArray_Resize(elem.tags, size + 1) < 0) {
      return false;
    }
    if (PyList_Append(elem.prop_list, data.get()) < 0) {
      PyByteArray_Resize(elem.tags, size);
      return false;
    }
    PyByteArray_AS_STRING(elem.tags)[size] = char(prop.tag);
    return true;
  }
  try {
    elem.props.append(prop);
  }
  catch (const std::bad_alloc &) {
    PyErr_NoMemory();
    return false;
  }
  Py_XINCREF(prop.payload);
  return true;
}

template<char Tag, int Size> PyObject *fbx_add_scalar(PyObject *object, PyObject *value)
{
  FBXProp prop{Tag, Size, {}};
  if constexpr (Tag == 'F' || Tag == 'D') {
    if (!PyFloat_Check(value)) {
      PyErr_SetString(PyExc_TypeError, "Expected an FBX float");
      return nullptr;
    }
    const double number = PyFloat_AS_DOUBLE(value);
    const int status = Tag == 'F' ? PyFloat_Pack4(number, prop.data, 1) :
                                    PyFloat_Pack8(number, prop.data, 1);
    if (status < 0) {
      return nullptr;
    }
  }
  else if constexpr (Tag == 'B' || Tag == 'C') {
    if constexpr (Tag == 'B') {
      if (!PyBool_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "Expected an FBX bool");
        return nullptr;
      }
      prop.data[0] = value == Py_True;
    }
    else {
      if (!PyBytes_Check(value) || PyBytes_GET_SIZE(value) != 1) {
        PyErr_SetString(PyExc_TypeError, "Expected one FBX character byte");
        return nullptr;
      }
      prop.data[0] = PyBytes_AS_STRING(value)[0];
    }
  }
  else {
    const long long number = PyLong_AsLongLong(value);
    if (number == -1 && PyErr_Occurred()) {
      return nullptr;
    }
    if constexpr (Size < 8) {
      constexpr int64_t limit = int64_t(1) << (8 * Size - 1);
      if (number < -limit || number >= limit) {
        PyErr_SetString(PyExc_OverflowError, "FBX integer is out of range");
        return nullptr;
      }
    }
    fbx_store_le(prop.data, uint64_t(number), Size);
  }
  if (!fbx_append_prop(*reinterpret_cast<FBXElemObject *>(object), prop)) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

template<char Tag> PyObject *fbx_add_bytes(PyObject *object, PyObject *value)
{
  if (!PyBytes_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "Expected FBX bytes");
    return nullptr;
  }
  const Py_ssize_t size = PyBytes_GET_SIZE(value);
  if (uint64_t(size) > UINT32_MAX) {
    PyErr_SetString(PyExc_OverflowError, "FBX byte string exceeds 32 bits");
    return nullptr;
  }
  FBXProp prop{Tag, 4, {}, value};
  fbx_store_le(prop.data, size, 4);
  if (!fbx_append_prop(*reinterpret_cast<FBXElemObject *>(object), prop)) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

PyObject *fbx_add_unicode(PyObject *object, PyObject *value)
{
  const PyRef utf8(PyUnicode_AsUTF8String(value));
  return utf8 ? fbx_add_bytes<'S'>(object, utf8.get()) : nullptr;
}

PyObject *fbx_add_frame(PyObject *object, PyObject *const *args, Py_ssize_t nargs)
{
  if (nargs != 2 || !PyBytes_Check(args[0]) || !PyBytes_Check(args[1])) {
    PyErr_SetString(PyExc_TypeError, "Expected two FBX string frame byte strings");
    return nullptr;
  }
  const auto first = PyBytes_GET_SIZE(args[0]);
  const auto second = PyBytes_GET_SIZE(args[1]);
  if (uint64_t(first) + uint64_t(second) > UINT32_MAX - 2) {
    PyErr_SetString(PyExc_OverflowError, "FBX string frame exceeds 32 bits");
    return nullptr;
  }
  const PyRef data(PyBytes_FromStringAndSize(nullptr, first + 2 + second));
  if (!data) {
    return nullptr;
  }
  char *dst = PyBytes_AS_STRING(data.get());
  memcpy(dst, PyBytes_AS_STRING(args[0]), first);
  memcpy(dst + first, "\0\1", 2);
  memcpy(dst + first + 2, PyBytes_AS_STRING(args[1]), second);
  return fbx_add_bytes<'S'>(object, data.get());
}

constexpr char fbx_compressor_key[] = "_bl_io_accel.fbx_array_compressor";

PyObject *fbx_set_compressor(PyObject *, PyObject *callback)
{
  if (callback != Py_None && !PyCallable_Check(callback)) {
    PyErr_SetString(PyExc_TypeError, "Expected an FBX compression callback or None");
    return nullptr;
  }
  PyObject *state = PyThreadState_GetDict();
  if (!state) {
    return PyErr_NoMemory();
  }
  PyObject *previous = PyDict_GetItemString(state, fbx_compressor_key);
  PyRef result(Py_NewRef(previous ? previous : Py_None));
  if (PyDict_SetItemString(state, fbx_compressor_key, callback) < 0) {
    return nullptr;
  }
  return result.release();
}

struct FBXArrayBuffer {
  Py_buffer view{};

  ~FBXArrayBuffer()
  {
    if (view.obj) {
      PyBuffer_Release(&view);
    }
  }
};

template<char Format, int Size> bool fbx_array_format(const Py_buffer &view)
{
  if (view.itemsize == 1 && view.ndim == 1 && (!view.format || strcmp(view.format, "B") == 0)) {
    return true;  // Raw bytes, including byte-oriented memoryviews.
  }
  if (!view.format || view.itemsize != Size) {
    return false;
  }
  const char *format = view.format;
  if (*format == '<' || *format == '>' || *format == '=' || *format == '@' || *format == '!') {
    format++;
  }
  return format[1] == '\0' && (format[0] == Format || (Format == 'b' && format[0] == '?') ||
                               ((Format == 'i' || Format == 'q') && format[0] == 'l') ||
                               (Format == 'B' && format[0] == 'b'));
}

template<char Tag, char Format, int Size>
PyObject *fbx_add_array(PyObject *object, PyObject *value)
{
  FBXArrayBuffer buffer;
  PyRef converted;
  if (PyObject_CheckBuffer(value)) {
    if (PyObject_GetBuffer(value, &buffer.view, PyBUF_FULL_RO) < 0) {
      return nullptr;
    }
    if (!fbx_array_format<Format, Size>(buffer.view)) {
      PyErr_SetString(PyExc_TypeError, "Incorrect FBX array buffer format");
      return nullptr;
    }
  }
  else {
    const PyRef module(PyImport_ImportModule("array"));
    const PyRef factory(module ? PyObject_GetAttrString(module.get(), "array") : nullptr);
    if (!factory) {
      return nullptr;
    }
    converted.reset(PyObject_CallFunction(factory.get(), "CO", int(Format), value));
    if (!converted || PyObject_GetBuffer(converted.get(), &buffer.view, PyBUF_FULL_RO) < 0) {
      return nullptr;
    }
  }

  const auto &view = buffer.view;
  if (view.len % Size || uint64_t(view.len) > UINT32_MAX) {
    PyErr_SetString(PyExc_ValueError, "Invalid FBX array byte length");
    return nullptr;
  }
  const char endian = view.format ? view.format[0] : '\0';
  const bool big_endian = endian == '>' || endian == '!' ||
                          (endian != '<' && std::endian::native == std::endian::big);
  const bool swap = Size > 1 && view.itemsize == Size && big_endian;
  PyRef data;
  if (PyBytes_Check(value)) {
    data.reset(Py_NewRef(value));
  }
  else {
    data.reset(PyBytes_FromStringAndSize(nullptr, view.len));
    if (!data) {
      return nullptr;
    }
    char *dst = PyBytes_AS_STRING(data.get());
    if (PyBuffer_ToContiguous(dst, &view, view.len, 'C') < 0) {
      return nullptr;
    }
    if (swap) {
      for (Py_ssize_t i = 0; i < view.len; i += Size) {
        std::reverse(dst + i, dst + i + Size);
      }
    }
  }

  const bool compress = view.len > 128;
  auto &elem = *reinterpret_cast<FBXElemObject *>(object);
  if (!fbx_elem_can_edit(elem)) {
    return nullptr;
  }
  if (compress) {
    PyObject *state = PyThreadState_GetDict();
    PyObject *callback = state ? PyDict_GetItemString(state, fbx_compressor_key) : nullptr;
    if (callback && callback != Py_None && !elem.prop_list) {
      const PyRef schedule(Py_NewRef(callback));
      const PyRef task(PyList_New(1));
      if (!task) {
        return nullptr;
      }
      PyList_SET_ITEM(task.get(), 0, Py_NewRef(Py_None));
      const PyRef scheduled(
          PyObject_CallFunction(schedule.get(), "OOn", task.get(), data.get(), view.len / Size));
      if (!scheduled || !fbx_append_prop(elem, FBXProp{Tag, 0, {}, task.get()})) {
        return nullptr;
      }
      Py_RETURN_NONE;
    }
    /* Use the same zlib implementation as the standalone encoder. */
    const PyRef module(PyImport_ImportModule("zlib"));
    const PyRef compressed(
        module ? PyObject_CallMethod(module.get(), "compress", "Oi", data.get(), 1) : nullptr);
    if (!compressed) {
      return nullptr;
    }
    if (!PyBytes_Check(compressed.get())) {
      PyErr_SetString(PyExc_TypeError, "zlib.compress must return bytes");
      return nullptr;
    }
    data.reset(Py_NewRef(compressed.get()));
  }

  const Py_ssize_t stored_size = PyBytes_GET_SIZE(data.get());
  if (uint64_t(stored_size) > UINT32_MAX) {
    PyErr_SetString(PyExc_OverflowError, "Compressed FBX array exceeds 32 bits");
    return nullptr;
  }
  FBXProp prop{Tag, 12, {}, data.get()};
  fbx_store_le(prop.data, view.len / Size, 4);
  fbx_store_le(prop.data + 4, compress, 4);
  fbx_store_le(prop.data + 8, stored_size, 4);
  if (!fbx_append_prop(*reinterpret_cast<FBXElemObject *>(object), prop)) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

PyObject *fbx_add_elem(PyObject *parent, PyObject *child)
{
  if (!fbx_attach(parent, child)) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

PyObject *fbx_elem_child(PyObject *, PyObject *const *args, Py_ssize_t nargs)
{
  if (nargs != 2) {
    PyErr_SetString(PyExc_TypeError, "Expected FBX parent and child id");
    return nullptr;
  }
  const char *data;
  Py_ssize_t size;
  if (!fbx_id_view(args[1], data, size)) {
    return nullptr;
  }
  PyRef child(fbx_elem_create(&FBXElemType, data, size));
  return child && fbx_attach(args[0], child.get()) ? child.release() : nullptr;
}

template<PyObject *(*Add)(PyObject *, PyObject *)>
PyObject *fbx_elem_single(PyObject *, PyObject *const *args, Py_ssize_t nargs)
{
  if (nargs != 3) {
    PyErr_SetString(PyExc_TypeError, "Expected FBX parent, child id and property value");
    return nullptr;
  }
  PyRef child(fbx_elem_child(nullptr, args, 2));
  const PyRef result(child ? Add(child.get(), args[2]) : nullptr);
  return result ? child.release() : nullptr;
}

PyObject *fbx_elem_prop(PyObject *, PyObject *const *args, Py_ssize_t nargs)
{
  if (nargs != 5 || !PyTuple_CheckExact(args[1]) || PyTuple_GET_SIZE(args[1]) < 2) {
    PyErr_SetString(PyExc_TypeError,
                    "Expected FBX parent, property definition, name, value and flags");
    return nullptr;
  }
  PyObject *definition = args[1];
  const PyRef child(fbx_elem_create(&FBXElemType, "P", 1));
  if (!child || !fbx_attach(args[0], child.get())) {
    return nullptr;
  }
  for (PyObject *text :
       {args[2], PyTuple_GET_ITEM(definition, 0), PyTuple_GET_ITEM(definition, 1), args[4]})
  {
    const PyRef result(fbx_add_bytes<'S'>(child.get(), text));
    if (!result) {
      return nullptr;
    }
  }
  const auto count = PyTuple_GET_SIZE(definition);
  if (count == 3) {
    const PyRef result(PyObject_CallFunctionObjArgs(
        PyTuple_GET_ITEM(definition, 2), child.get(), args[3], nullptr));
    if (!result) {
      return nullptr;
    }
  }
  else if (count > 3) {
    const PyRef values(PyObject_GetIter(args[3]));
    if (!values) {
      return nullptr;
    }
    for (Py_ssize_t i = 2; i < count; i++) {
      const PyRef value(PyIter_Next(values.get()));
      if (!value) {
        if (PyErr_Occurred()) {
          return nullptr;
        }
        break;
      }
      const PyRef result(PyObject_CallFunctionObjArgs(
          PyTuple_GET_ITEM(definition, i), child.get(), value.get(), nullptr));
      if (!result) {
        return nullptr;
      }
    }
  }
  Py_RETURN_NONE;
}

PyGetSetDef fbx_elem_attributes[] = {
    {"id", fbx_elem_get_id, fbx_elem_set_id, nullptr, nullptr},
    {"props",
     fbx_elem_get<FBXAttribute::Props>,
     fbx_elem_set<FBXAttribute::Props>,
     nullptr,
     nullptr},
    {"props_type",
     fbx_elem_get<FBXAttribute::Tags>,
     fbx_elem_set<FBXAttribute::Tags>,
     nullptr,
     nullptr},
    {"elems",
     fbx_elem_get<FBXAttribute::Children>,
     fbx_elem_set<FBXAttribute::Children>,
     nullptr,
     nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

PyMethodDef fbx_elem_methods[] = {
    {"add_bool", fbx_add_scalar<'B', 1>, METH_O, nullptr},
    {"add_char", fbx_add_scalar<'C', 1>, METH_O, nullptr},
    {"add_int8", fbx_add_scalar<'Z', 1>, METH_O, nullptr},
    {"add_int16", fbx_add_scalar<'Y', 2>, METH_O, nullptr},
    {"add_int32", fbx_add_scalar<'I', 4>, METH_O, nullptr},
    {"add_int64", fbx_add_scalar<'L', 8>, METH_O, nullptr},
    {"add_float32", fbx_add_scalar<'F', 4>, METH_O, nullptr},
    {"add_float64", fbx_add_scalar<'D', 8>, METH_O, nullptr},
    {"add_bytes", fbx_add_bytes<'R'>, METH_O, nullptr},
    {"add_string", fbx_add_bytes<'S'>, METH_O, nullptr},
    {"add_string_unicode", fbx_add_unicode, METH_O, nullptr},
    {"add_bool_array", fbx_add_array<'b', 'b', 1>, METH_O, nullptr},
    {"add_byte_array", fbx_add_array<'c', 'B', 1>, METH_O, nullptr},
    {"add_int32_array", fbx_add_array<'i', 'i', 4>, METH_O, nullptr},
    {"add_int64_array", fbx_add_array<'l', 'q', 8>, METH_O, nullptr},
    {"add_float32_array", fbx_add_array<'f', 'f', 4>, METH_O, nullptr},
    {"add_float64_array", fbx_add_array<'d', 'd', 8>, METH_O, nullptr},
    {"add_string_frame", _PyCFunction_CAST(fbx_add_frame), METH_FASTCALL, nullptr},
    {"add_elem", fbx_add_elem, METH_O, nullptr},
    {nullptr, nullptr, 0, nullptr},
};

struct FBXWriter {
  const ModuleState &names;
  const int field_size;
  const uint64_t start_offset;
  blender::Vector<uint8_t> buffer;

  bool append(const void *data, const Py_ssize_t size)
  {
    if (size) {
      buffer.extend(static_cast<const uint8_t *>(data), size);
    }
    return check_offset();
  }

  bool check_offset() const
  {
    if (field_size == 4 && start_offset + uint64_t(buffer.size()) > UINT32_MAX) {
      PyErr_SetString(PyExc_OverflowError, "FBX 7400 offsets exceed 32 bits");
      return false;
    }
    return true;
  }

  void patch(int64_t position, uint64_t value)
  {
    for (int byte = 0; byte < field_size; byte++, value >>= 8) {
      buffer[position + byte] = uint8_t(value);
    }
  }

  bool write_native(const FBXElemObject &elem, bool is_root, bool is_last)
  {
    if (is_root ? !elem.id.empty() : elem.id.empty()) {
      PyErr_SetString(PyExc_ValueError, "Invalid FBX element id length");
      return false;
    }
    const int metadata_size = field_size * 3;
    const int sentinel_size = metadata_size + 1;
    const int64_t start = buffer.size();
    int64_t props_length = 0;
    if (!is_root) {
      buffer.resize(start + sentinel_size, 0);
      buffer[start + metadata_size] = uint8_t(elem.id.size());
      if (!append(elem.id.data(), elem.id.size())) {
        return false;
      }
      const int64_t props_start = buffer.size();
      for (const FBXProp &prop : elem.props) {
        buffer.append(prop.tag);
        PyObject *payload = fbx_prop_payload(prop);
        if ((prop.payload && !payload) || !append(prop.data, prop.size) ||
            (payload && !append(PyBytes_AS_STRING(payload), PyBytes_GET_SIZE(payload))))
        {
          return false;
        }
      }
      props_length = buffer.size() - props_start;
    }

    const int64_t child_count = elem.children.size();
    for (int64_t i = 0; i < child_count; i++) {
      if (!write_elem(elem.children[i], false, i + 1 == child_count)) {
        return false;
      }
    }
    if (!elem.children.is_empty() || (elem.props.is_empty() && !is_last) ||
        elem.id == "AnimationStack" || elem.id == "AnimationLayer")
    {
      buffer.resize(buffer.size() + sentinel_size, 0);
    }
    if (!check_offset()) {
      return false;
    }
    if (!is_root) {
      patch(start, start_offset + uint64_t(buffer.size()));
      patch(start + field_size, elem.props.size());
      patch(start + 2 * field_size, props_length);
    }
    return true;
  }

  bool write_elem(PyObject *elem, bool is_root, bool is_last)
  {
    const RecursionGuard recursion;
    if (!recursion.entered) {
      return false;
    }

    if (Py_IS_TYPE(elem, &FBXElemType)) {
      auto &native = *reinterpret_cast<FBXElemObject *>(elem);
      if (native.writing) {
        PyErr_SetString(PyExc_RecursionError, "Cycle in FBX element tree");
        return false;
      }
      if (!native.prop_list && !native.child_list) {
        const FBXWriteGuard guard(native);
        return write_native(native, is_root, is_last);
      }
    }

    const PyRef id(PyObject_GetAttr(elem, names.id));
    const PyRef props(id ? PyObject_GetAttr(elem, names.props) : nullptr);
    const PyRef children(props ? PyObject_GetAttr(elem, names.elems) : nullptr);
    if (!children) {
      return false;
    }
    if (!PyBytes_Check(id.get()) || !PyList_CheckExact(props.get()) ||
        !PyList_CheckExact(children.get()))
    {
      PyErr_SetString(PyExc_ValueError, "Invalid FBX element id, properties or children");
      return false;
    }

    const Py_ssize_t id_size = PyBytes_GET_SIZE(id.get());
    const PyRef prop_items(PySequence_Tuple(props.get()));
    const PyRef child_items(prop_items ? PySequence_Tuple(children.get()) : nullptr);
    if (!child_items) {
      return false;
    }
    const Py_ssize_t prop_count = PyTuple_GET_SIZE(prop_items.get());
    const int metadata_size = field_size * 3;
    const int sentinel_size = metadata_size + 1;
    const int64_t start = buffer.size();
    int64_t props_length = 0;
    if (is_root ? id_size != 0 : (id_size == 0 || id_size > 255)) {
      PyErr_SetString(PyExc_ValueError, "Invalid FBX element id length");
      return false;
    }

    if (!is_root) {
      const PyRef tags(PyObject_GetAttr(elem, names.props_type));
      if (!tags) {
        return false;
      }
      if (!PyByteArray_Check(tags.get()) || PyByteArray_GET_SIZE(tags.get()) != prop_count) {
        PyErr_SetString(PyExc_ValueError, "Invalid FBX property tags");
        return false;
      }

      const PyRef tag_bytes(
          PyBytes_FromStringAndSize(PyByteArray_AS_STRING(tags.get()), prop_count));
      if (!tag_bytes) {
        return false;
      }

      buffer.resize(start + sentinel_size, 0);
      buffer[start + metadata_size] = uint8_t(id_size);
      if (!append(PyBytes_AS_STRING(id.get()), id_size)) {
        return false;
      }

      const int64_t props_start = buffer.size();
      for (Py_ssize_t index = 0; index < prop_count; index++) {
        PyObject *prop = PyTuple_GET_ITEM(prop_items.get(), index);
        buffer.append(uint8_t(PyBytes_AS_STRING(tag_bytes.get())[index]));
        if (PyBytes_Check(prop)) {
          if (!append(PyBytes_AS_STRING(prop), PyBytes_GET_SIZE(prop))) {
            return false;
          }
        }
        else if (PyByteArray_Check(prop)) {
          if (!append(PyByteArray_AS_STRING(prop), PyByteArray_GET_SIZE(prop))) {
            return false;
          }
        }
        else {
          PyErr_SetString(PyExc_ValueError, "FBX property data must be bytes or bytearray");
          return false;
        }
      }
      props_length = buffer.size() - props_start;
    }

    const Py_ssize_t child_count = PyTuple_GET_SIZE(child_items.get());
    for (Py_ssize_t index = 0; index < child_count; index++) {
      PyObject *child = PyTuple_GET_ITEM(child_items.get(), index);
      if (!write_elem(child, false, index + 1 == child_count)) {
        return false;
      }
    }
    const char *id_data = PyBytes_AS_STRING(id.get());
    const bool always_sentinel = (id_size == 14 && memcmp(id_data, "AnimationStack", 14) == 0) ||
                                 (id_size == 14 && memcmp(id_data, "AnimationLayer", 14) == 0);
    if (child_count || (!prop_count && !is_last) || always_sentinel) {
      buffer.resize(buffer.size() + sentinel_size, 0);
    }
    if (!check_offset()) {
      return false;
    }
    if (!is_root) {
      patch(start, start_offset + uint64_t(buffer.size()));
      patch(start + field_size, prop_count);
      patch(start + 2 * field_size, props_length);
    }
    return true;
  }
};

PyObject *fbx_serialize_body(PyObject *module, PyObject *args)
{
  PyObject *root;
  int version;
  Py_ssize_t start_offset;
  if (!PyArg_ParseTuple(args, "Oin:fbx_serialize_body", &root, &version, &start_offset)) {
    return nullptr;
  }
  if (start_offset < 0) {
    PyErr_SetString(PyExc_ValueError, "FBX start offset must be nonnegative");
    return nullptr;
  }
  const auto &names = *static_cast<ModuleState *>(PyModule_GetState(module));
  try {
    FBXWriter writer{names, version < 7500 ? 4 : 8, uint64_t(start_offset), {}};
    if (!writer.check_offset() || !writer.write_elem(root, true, false)) {
      return nullptr;
    }
    return PyBytes_FromStringAndSize(reinterpret_cast<const char *>(writer.buffer.data()),
                                     writer.buffer.size());
  }
  catch (const std::bad_alloc &) {
    return PyErr_NoMemory();
  }
}

struct BufferView {
  Py_buffer view{};

  ~BufferView()
  {
    if (view.obj) {
      PyBuffer_Release(&view);
    }
  }

  int32_t read(Py_ssize_t index) const
  {
    int32_t value;
    memcpy(&value, static_cast<const char *>(view.buf) + index * sizeof(value), sizeof(value));
    return value;
  }
};

PyObject *fbx_unique_rows(PyObject *, PyObject *array)
{
  BufferView buffer;
  if (PyObject_GetBuffer(array, &buffer.view, PyBUF_C_CONTIGUOUS | PyBUF_FORMAT) < 0) {
    return nullptr;
  }
  const Py_buffer &view = buffer.view;
  const char *format = view.format;
  if (!format) {
    Py_RETURN_NONE;
  }
  if (*format == '@' || *format == '=') {
    format++;
  }
  if (view.ndim != 2 || view.shape[1] < 2 || view.shape[1] > 4 ||
      view.shape[0] < 0 || view.shape[0] > INT32_MAX ||
      !((view.itemsize == 4 && (strcmp(format, "f") == 0 || strcmp(format, "i") == 0 ||
                               (sizeof(long) == 4 && strcmp(format, "l") == 0))) ||
        (view.itemsize == 8 && strcmp(format, "d") == 0)))
  {
    Py_RETURN_NONE;
  }
  const int32_t count = int32_t(view.shape[0]);
  const size_t stride = view.shape[1] * view.itemsize;
  const auto row = [&](int32_t index) {
    return std::string_view(static_cast<const char *>(view.buf) + size_t(index) * stride, stride);
  };
  try {
    /* Keep the table below 50% load. Its entries index the first occurrence of each row. */
    const size_t capacity = std::bit_ceil(std::max(size_t(1), size_t(count) * 2));
    std::vector<int32_t> table(capacity, -1);
    std::vector<int32_t> first;
    std::vector<int32_t> inverse(count);
    for (int32_t i = 0; i < count; i++) {
      const auto key = row(i);
      uint64_t hash = std::hash<std::string_view>{}(key);
      hash ^= hash >> 33;
      hash *= 0xff51afd7ed558ccdULL;
      hash ^= hash >> 33;
      size_t slot = hash & (capacity - 1);
      while (table[slot] != -1 && row(first[table[slot]]) != key) {
        slot = (slot + 1) & (capacity - 1);
      }
      if (table[slot] == -1) {
        table[slot] = int32_t(first.size());
        first.push_back(i);
      }
      inverse[i] = table[slot];
    }

    std::vector<int32_t> order(first.size());
    for (size_t i = 0; i < order.size(); i++) {
      order[i] = int32_t(i);
    }
    /* Match fast_first_axis_flat: uint64 for eight bytes, otherwise UCS4 code units. */
    std::sort(order.begin(), order.end(), [&](int32_t a, int32_t b) {
      const auto left = row(first[a]);
      const auto right = row(first[b]);
      if (stride == 8) {
        uint64_t x, y;
        memcpy(&x, left.data(), sizeof(x));
        memcpy(&y, right.data(), sizeof(y));
        return x < y;
      }
      for (size_t offset = 0; offset < stride; offset += sizeof(uint32_t)) {
        uint32_t x, y;
        memcpy(&x, left.data() + offset, sizeof(x));
        memcpy(&y, right.data() + offset, sizeof(y));
        if (x != y) {
          return x < y;
        }
      }
      return false;
    });
    const PyRef unique(PyByteArray_FromStringAndSize(nullptr, first.size() * stride));
    if (!unique) {
      return nullptr;
    }
    char *output = PyByteArray_AS_STRING(unique.get());
    std::vector<int32_t> remap(first.size());
    for (size_t i = 0; i < order.size(); i++) {
      remap[order[i]] = int32_t(i);
      memcpy(output + i * stride, row(first[order[i]]).data(), stride);
    }
    for (int32_t &index : inverse) {
      index = remap[index];
    }
    const PyRef indices(PyBytes_FromStringAndSize(reinterpret_cast<const char *>(inverse.data()),
                                                 count * Py_ssize_t(sizeof(int32_t))));
    return indices ? PyTuple_Pack(2, unique.get(), indices.get()) : nullptr;
  }
  catch (const std::bad_alloc &) {
    return PyErr_NoMemory();
  }
}

PyObject *fbx_unique_edge_indices(PyObject * /*module*/, PyObject *args)
{
  PyObject *edge_vertices;
  PyObject *corner_edges;
  if (!PyArg_ParseTuple(args, "OO:fbx_unique_edge_indices", &edge_vertices, &corner_edges)) {
    return nullptr;
  }

  BufferView vertices;
  BufferView corners;
  constexpr int flags = PyBUF_ND | PyBUF_FORMAT | PyBUF_C_CONTIGUOUS;
  if (PyObject_GetBuffer(edge_vertices, &vertices.view, flags) < 0 ||
      PyObject_GetBuffer(corner_edges, &corners.view, flags) < 0)
  {
    return nullptr;
  }

  const auto is_native_int32 = [](const Py_buffer &view) {
    const char *format = view.format;
    if (!format || view.itemsize != sizeof(int32_t)) {
      return false;
    }
    if (*format == '@' || *format == '=') {
      format++;
    }
    return strcmp(format, "i") == 0 || (sizeof(long) == 4 && strcmp(format, "l") == 0);
  };
  /* The exporter passes vertex pairs as a contiguous (edge_count, 2) array. */
  const bool vertex_shape_valid = vertices.view.ndim == 1 ||
                                  (vertices.view.ndim == 2 && vertices.view.shape[1] == 2);
  if (!vertex_shape_valid || corners.view.ndim != 1 || !is_native_int32(vertices.view) ||
      !is_native_int32(corners.view))
  {
    PyErr_SetString(PyExc_TypeError,
                    "Expected native int32 FBX edge pairs and a one-dimensional corner buffer");
    return nullptr;
  }

  constexpr Py_ssize_t stride = sizeof(int32_t);
  const Py_ssize_t edge_count = vertices.view.len / (2 * stride);
  const Py_ssize_t corner_count = corners.view.len / stride;
  if (vertices.view.len % (2 * stride) || corners.view.len % stride ||
      corner_count > uint64_t(INT32_MAX) + 1)
  {
    PyErr_SetString(PyExc_ValueError, "Invalid FBX edge buffer size");
    return nullptr;
  }

  try {
    blender::Vector<uint8_t> seen_edges(edge_count, 0);
    blender::Vector<int32_t> indices;
    std::unordered_set<uint64_t> seen_pairs;
    for (Py_ssize_t corner = 0; corner < corner_count; corner++) {
      const int32_t edge = corners.read(corner);
      if (edge < 0 || edge >= edge_count) {
        PyErr_SetString(PyExc_ValueError, "FBX corner edge index is out of range");
        return nullptr;
      }
      if (seen_edges[edge]) {
        continue;
      }
      seen_edges[edge] = 1;

      /* Different Blender edges can have the same endpoints. Keep the first corner of
       * each undirected vertex pair, including corners synthesized for loose edges. */
      const uint32_t first = vertices.read(Py_ssize_t(edge) * 2);
      const uint32_t second = vertices.read(Py_ssize_t(edge) * 2 + 1);
      const uint64_t pair = (uint64_t(std::min(first, second)) << 32) | std::max(first, second);
      if (seen_pairs.insert(pair).second) {
        indices.append(int32_t(corner));
      }
    }
    return PyBytes_FromStringAndSize(reinterpret_cast<const char *>(indices.data()),
                                     indices.size() * stride);
  }
  catch (const std::bad_alloc &) {
    return PyErr_NoMemory();
  }
}

struct JsonFixer {
  const ModuleState &names;
  PyObject *passthrough;
  PyObject *keep_declarations;
  PyObject *include_value;
  PyObject *fix_special;

  PyObject *fix(PyObject *object) const
  {
    const RecursionGuard recursion;
    if (!recursion.entered) {
      return nullptr;
    }

    if (PyDict_CheckExact(object)) {
      const PyRef fixed(PyDict_New());
      if (!fixed) {
        return nullptr;
      }
      const PyRef items(PyObject_CallMethodNoArgs(object, names.items));
      const PyRef iterator(items ? PyObject_GetIter(items.get()) : nullptr);
      if (!iterator) {
        return nullptr;
      }
      while (const PyRef entry{PyIter_Next(iterator.get())}) {
        PyObject *key = PyTuple_GET_ITEM(entry.get(), 0);
        PyObject *child = PyTuple_GET_ITEM(entry.get(), 1);
        if (child == Py_None) {
          continue;
        }
        const int is_extras = PyObject_RichCompareBool(key, names.extras, Py_EQ);
        if (is_extras < 0) {
          return nullptr;
        }
        if (is_extras) {
          if (PyDict_SetItem(fixed.get(), key, child) < 0) {
            return nullptr;
          }
          continue;
        }
        if ((PyDict_CheckExact(child) && PyDict_GET_SIZE(child) != 0) ||
            (PyList_CheckExact(child) && PyList_GET_SIZE(child) != 0) ||
            (!PyDict_Check(child) && !PyList_Check(child)))
        {
          if (PyList_Append(keep_declarations, key) < 0) {
            return nullptr;
          }
        }
        else {
          const PyRef include(PyObject_CallFunctionObjArgs(include_value, key, child, nullptr));
          if (!include) {
            return nullptr;
          }
          const int keep = PyObject_IsTrue(include.get());
          if (keep < 0) {
            return nullptr;
          }
          if (!keep) {
            continue;
          }
        }
        const int keep_as_is = PySequence_Contains(passthrough, key);
        if (keep_as_is < 0) {
          return nullptr;
        }
        const PyRef value(keep_as_is ? Py_NewRef(child) : fix(child));
        if (!value || PyDict_SetItem(fixed.get(), key, value.get()) < 0) {
          return nullptr;
        }
      }
      return PyErr_Occurred() ? nullptr : Py_NewRef(fixed.get());
    }
    if (PyList_CheckExact(object)) {
      const PyRef fixed(PyList_New(0));
      if (!fixed) {
        return nullptr;
      }
      for (Py_ssize_t index = 0; index < PyList_GET_SIZE(object); index++) {
        const PyRef item(Py_NewRef(PyList_GET_ITEM(object, index)));
        const PyRef value(fix(item.get()));
        if (!value || PyList_Append(fixed.get(), value.get()) < 0) {
          return nullptr;
        }
      }
      return Py_NewRef(fixed.get());
    }
    if (PyFloat_CheckExact(object)) {
      const double value = PyFloat_AS_DOUBLE(object);
      if (!std::isfinite(value) || std::trunc(value) == value) {
        return PyLong_FromDouble(value);
      }
    }
    else if (PyDict_Check(object) || PyList_Check(object) || PyFloat_Check(object)) {
      /* Subclasses can override iteration, length and numeric conversion. */
      return PyObject_CallOneArg(fix_special, object);
    }
    return Py_NewRef(object);
  }
};

PyObject *gltf_fix_json(PyObject *module, PyObject *args)
{
  PyObject *object;
  const auto &names = *static_cast<ModuleState *>(PyModule_GetState(module));
  JsonFixer fixer{names, nullptr, nullptr, nullptr, nullptr};
  if (!PyArg_ParseTuple(args,
                        "OOO!OO:gltf_fix_json",
                        &object,
                        &fixer.passthrough,
                        &PyList_Type,
                        &fixer.keep_declarations,
                        &fixer.include_value,
                        &fixer.fix_special))
  {
    return nullptr;
  }
  return fixer.fix(object);
}

bool gltf_traverse_primitive(PyObject *value)
{
  return value == Py_None || PyBool_Check(value) || PyLong_CheckExact(value) ||
         PyFloat_CheckExact(value) || PyUnicode_CheckExact(value);
}

struct GltfTraversal {
  const ModuleState &state;
  PyObject *properties;
  PyObject *root_properties;
  PyObject *animation_target;
  PyObject *finish_property;
  PyObject *reference;
  PyObject *fallback;

  bool visit_schema_members(PyObject *dict)
  {
    const PyRef keys(PyDict_Keys(dict));
    if (!keys || PyList_Sort(keys.get()) < 0) {
      return false;
    }
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(keys.get()); i++) {
      const PyRef key(Py_NewRef(PyList_GET_ITEM(keys.get(), i)));
      PyObject *borrowed = PyDict_GetItemWithError(dict, key.get());
      if (!borrowed) {
        if (!PyErr_Occurred()) {
          PyErr_SetObject(PyExc_KeyError, key.get());
        }
        return false;
      }
      if (!gltf_traverse_primitive(borrowed)) {
        const PyRef child(Py_NewRef(borrowed));
        const PyRef value(visit(child.get()));
        if (!value || PyDict_SetItem(dict, key.get(), value.get()) < 0) {
          return false;
        }
      }
    }
    return true;
  }

  PyObject *visit(PyObject *node)
  {
    if (gltf_traverse_primitive(node)) {
      return Py_NewRef(node);
    }
    const RecursionGuard recursion;
    if (!recursion.entered) {
      return nullptr;
    }
    if (PyList_CheckExact(node)) {
      for (Py_ssize_t i = 0; i < PyList_GET_SIZE(node); i++) {
        PyObject *borrowed = PyList_GET_ITEM(node, i);
        if (!gltf_traverse_primitive(borrowed)) {
          const PyRef child(Py_NewRef(borrowed));
          PyRef value(visit(child.get()));
          if (!value || PyList_SetItem(node, i, value.release()) < 0) {
            return nullptr;
          }
        }
      }
      return Py_NewRef(node);
    }
    if (PyDict_CheckExact(node)) {
      const PyRef items(PyObject_CallMethodNoArgs(node, state.items));
      const PyRef iterator(items ? PyObject_GetIter(items.get()) : nullptr);
      if (!iterator) {
        return nullptr;
      }
      while (const PyRef item{PyIter_Next(iterator.get())}) {
        PyObject *borrowed = PyTuple_GET_ITEM(item.get(), 1);
        if (!gltf_traverse_primitive(borrowed)) {
          const PyRef key(Py_NewRef(PyTuple_GET_ITEM(item.get(), 0)));
          const PyRef child(Py_NewRef(borrowed));
          const PyRef value(visit(child.get()));
          if (!value || PyDict_SetItem(node, key.get(), value.get()) < 0) {
            return nullptr;
          }
        }
      }
      return PyErr_Occurred() ? nullptr : Py_NewRef(node);
    }

    PyObject *type = reinterpret_cast<PyObject *>(Py_TYPE(node));
    const int is_root_property = PyDict_Contains(root_properties, type);
    const int is_property = is_root_property == 0 ? PySet_Contains(properties, type) :
                                                    is_root_property;
    if (is_property < 0) {
      return nullptr;
    }
    if (!is_property) {
      // Python handles binary buffers, images, extensions, and container subclasses.
      return PyObject_CallOneArg(fallback, node);
    }

    const PyRef members(PyObject_GetAttr(node, state.dict_attr));
    if (!members) {
      return nullptr;
    }
    if (!PyDict_CheckExact(members.get())) {
      return PyObject_CallOneArg(fallback, node);
    }
    // Schema fields are sorted because visiting them assigns buffer and root indices.
    if (!visit_schema_members(members.get())) {
      return nullptr;
    }
    type = reinterpret_cast<PyObject *>(Py_TYPE(node));
    PyRef result(type == animation_target ? PyObject_CallOneArg(finish_property, node) :
                                            Py_NewRef(node));
    if (result && is_root_property) {
      return PyObject_CallOneArg(reference, result.get());
    }
    return result.release();
  }
};

PyObject *gltf_traverse(PyObject *module, PyObject *args)
{
  PyObject *node;
  GltfTraversal traversal{*static_cast<ModuleState *>(PyModule_GetState(module))};
  if (!PyArg_ParseTuple(args,
                        "O!O!OOOOO:gltf_traverse",
                        &PySet_Type,
                        &traversal.properties,
                        &PyDict_Type,
                        &traversal.root_properties,
                        &traversal.animation_target,
                        &traversal.finish_property,
                        &traversal.reference,
                        &traversal.fallback,
                        &node))
  {
    return nullptr;
  }
  return traversal.visit(node);
}


int module_traverse(PyObject *module, visitproc visit, void *arg)
{
  const auto &state = *static_cast<ModuleState *>(PyModule_GetState(module));
  Py_VISIT(state.id);
  Py_VISIT(state.props);
  Py_VISIT(state.props_type);
  Py_VISIT(state.elems);
  Py_VISIT(state.extras);
  Py_VISIT(state.items);
  Py_VISIT(state.dict_attr);
  return 0;
}

int module_clear(PyObject *module)
{
  auto &state = *static_cast<ModuleState *>(PyModule_GetState(module));
  Py_CLEAR(state.id);
  Py_CLEAR(state.props);
  Py_CLEAR(state.props_type);
  Py_CLEAR(state.elems);
  Py_CLEAR(state.extras);
  Py_CLEAR(state.items);
  Py_CLEAR(state.dict_attr);
  return 0;
}

void module_free(void *module)
{
  module_clear(static_cast<PyObject *>(module));
}

PyMethodDef methods[] = {
    {"fbx_set_compressor", fbx_set_compressor, METH_O, nullptr},
    {"fbx_elem_child", _PyCFunction_CAST(fbx_elem_child), METH_FASTCALL, nullptr},
    {"fbx_elem_prop", _PyCFunction_CAST(fbx_elem_prop), METH_FASTCALL, nullptr},
    {"fbx_elem_single_bool",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'B', 1>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_char",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'C', 1>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_int8",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'Z', 1>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_int16",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'Y', 2>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_int32",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'I', 4>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_int64",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'L', 8>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_float32",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'F', 4>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_float64",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_scalar<'D', 8>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_bytes",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_bytes<'R'>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_string",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_bytes<'S'>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_string_unicode",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_unicode>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_bool_array",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_array<'b', 'b', 1>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_byte_array",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_array<'c', 'B', 1>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_int32_array",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_array<'i', 'i', 4>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_int64_array",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_array<'l', 'q', 8>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_float32_array",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_array<'f', 'f', 4>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_elem_single_float64_array",
     _PyCFunction_CAST((fbx_elem_single<fbx_add_array<'d', 'd', 8>>)),
     METH_FASTCALL,
     nullptr},
    {"fbx_serialize_body", fbx_serialize_body, METH_VARARGS, "Serialize the FBX element body."},
    {"fbx_unique_rows", fbx_unique_rows, METH_O, "Deduplicate contiguous FBX row keys."},
    {"fbx_unique_edge_indices",
     fbx_unique_edge_indices,
     METH_VARARGS,
     "Return first corner indices for unique edges as native-endian int32 bytes."},
    {"gltf_traverse", gltf_traverse, METH_VARARGS, "Flatten a glTF export graph."},
    {"gltf_fix_json", gltf_fix_json, METH_VARARGS, "Normalize glTF JSON values for export."},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT,
    "_bl_io_accel",
    nullptr,
    sizeof(ModuleState),
    methods,
    nullptr,
    module_traverse,
    module_clear,
    module_free,
};

}  // namespace

PyMODINIT_FUNC PyInit__bl_io_accel()
{
  const PyRef module(PyModule_Create(&module_def));
  if (!module) {
    return nullptr;
  }
  auto &state = *static_cast<ModuleState *>(PyModule_GetState(module.get()));
  state.id = PyUnicode_InternFromString("id");
  state.props = PyUnicode_InternFromString("props");
  state.props_type = PyUnicode_InternFromString("props_type");
  state.elems = PyUnicode_InternFromString("elems");
  state.extras = PyUnicode_InternFromString("extras");
  state.items = PyUnicode_InternFromString("items");
  state.dict_attr = PyUnicode_InternFromString("__dict__");
  if (!state.id || !state.props || !state.props_type || !state.elems || !state.extras ||
      !state.items || !state.dict_attr)
  {
    return nullptr;
  }
  FBXElemType.tp_name = "_bl_io_accel.FBXElem";
  FBXElemType.tp_basicsize = sizeof(FBXElemObject);
  FBXElemType.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC;
  FBXElemType.tp_new = fbx_elem_new;
  FBXElemType.tp_dealloc = fbx_elem_dealloc;
  FBXElemType.tp_traverse = fbx_elem_traverse;
  FBXElemType.tp_clear = fbx_elem_clear;
  FBXElemType.tp_methods = fbx_elem_methods;
  FBXElemType.tp_getset = fbx_elem_attributes;
  if (PyType_Ready(&FBXElemType) < 0 ||
      PyModule_AddObjectRef(module.get(), "FBXElem", reinterpret_cast<PyObject *>(&FBXElemType)) <
          0)
  {
    return nullptr;
  }
  return Py_NewRef(module.get());
}
