/* SPDX-FileCopyrightText: 2011-2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "final_engine.hh"
#include "preview_engine.hh"
#include "viewport_engine.hh"

#include <Python.h>

#include "RE_engine.h"

#include "../generic/py_capi_utils.hh"
#include "bpy_rna.hh"

#include "BKE_global.hh"
#include "BKE_context.hh"

#include "RNA_prototypes.hh"

#include "hydra/image.hh"

namespace blender {

namespace render::hydra {

template<typename T> T *pyrna_to_pointer(PyObject *pyobject, const StructRNA *rnatype)
{
  const PointerRNA *ptr = pyrna_struct_as_ptr_or_null(pyobject, rnatype);
  return (ptr) ? static_cast<T *>(ptr->data) : nullptr;
}

static pxr::VtValue get_setting_val(PyObject *pyval);

/* USDNODES: an engine handle from Python (`engine.engine_ptr`), or a TypeError: None or 0 was
 * dereferenced (USD Nodes plan 37 > B3). */
template<typename T> static T *engine_handle(PyObject *pyengine)
{
  void *pointer = PyLong_AsVoidPtr(pyengine);
  if (pointer == nullptr) {
    if (!PyErr_Occurred()) {
      PyErr_SetString(PyExc_TypeError, "no engine (None or 0)");
    }
    return nullptr;
  }
  return static_cast<T *>(pointer);
}

static PyObject *engine_create_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pysettings = nullptr;
  char *engine_type, *render_delegate_id;
  if (!PyArg_ParseTuple(args,
                        "O" /* `engine` */
                        "s" /* `engine_type` */
                        "s" /* `render_delegate_id` */
                        "|O" /* USDNODES: `delegate_settings`, a dict */
                        ":engine_create",
                        &pyengine,
                        &engine_type,
                        &render_delegate_id,
                        &pysettings))
  {
    return nullptr;
  }

  RenderEngine *bl_engine = pyrna_to_pointer<RenderEngine>(pyengine, RNA_RenderEngine);

  /* USDNODES: the delegate's settings when it is made (feature "engine_create_settings"). */
  pxr::HdRenderSettingsMap delegate_settings;
  if (pysettings && pysettings != Py_None) {
    if (!PyDict_Check(pysettings)) {
      PyErr_SetString(PyExc_TypeError, "engine_create: delegate_settings must be a dict");
      return nullptr;
    }
    PyObject *pykey, *pyval;
    Py_ssize_t pos = 0;
    while (PyDict_Next(pysettings, &pos, &pykey, &pyval)) {
      const char *key = PyUnicode_AsUTF8(pykey);
      if (key == nullptr) {
        return nullptr;
      }
      delegate_settings[pxr::TfToken(key)] = get_setting_val(pyval);
      if (PyErr_Occurred()) {
        return nullptr;
      }
    }
  }

  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %s", engine_type);
  Engine *engine = nullptr;
  try {
    if (STREQ(engine_type, "VIEWPORT")) {
      engine = new ViewportEngine(bl_engine, render_delegate_id, delegate_settings);
    }
    else if (STREQ(engine_type, "PREVIEW")) {
      engine = new PreviewEngine(bl_engine, render_delegate_id, delegate_settings);
    }
    else {
      engine = new FinalEngine(bl_engine, render_delegate_id, delegate_settings);
    }
  }
  catch (std::runtime_error &e) {
    CLOG_ERROR(LOG_HYDRA_RENDER, "%s", e.what());
  }

  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %p", engine);
  return PyLong_FromVoidPtr(engine);
}

static PyObject *engine_free_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  if (!PyArg_ParseTuple(args,
                        "O" /* `engine` */
                        ":engine_free",
                        &pyengine))
  {
    return nullptr;
  }

  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %p", engine);
  delete engine;

  Py_RETURN_NONE;
}

static PyObject *engine_update_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pydepsgraph, *pycontext;
  if (!PyArg_ParseTuple(args,
                        "O" /* `engine` */
                        "O" /* `depsgraph` */
                        "O" /* `context` */
                        ":engine_update",
                        &pyengine,
                        &pydepsgraph,
                        &pycontext))
  {
    return nullptr;
  }

  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  Depsgraph *depsgraph = pyrna_to_pointer<Depsgraph>(pydepsgraph, RNA_Depsgraph);
  bContext *context = pyrna_to_pointer<bContext>(pycontext, RNA_Context);

  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %p", engine);
  engine->sync(depsgraph, context);

  Py_RETURN_NONE;
}

static PyObject *engine_render_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  if (!PyArg_ParseTuple(args,
                        "O" /* `engine` */
                        ":engine_render",
                        &pyengine))
  {
    return nullptr;
  }

  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }

  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %p", engine);

  /* Allow Blender to execute other Python scripts. */
  Py_BEGIN_ALLOW_THREADS;
  engine->render();
  Py_END_ALLOW_THREADS;

  Py_RETURN_NONE;
}

static PyObject *engine_view_draw_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pycontext;
  if (!PyArg_ParseTuple(args,
                        "O" /* `engine` */
                        "O" /* `context` */
                        ":engine_view_draw",
                        &pyengine,
                        &pycontext))
  {
    return nullptr;
  }

  ViewportEngine *engine = engine_handle<ViewportEngine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  bContext *context = pyrna_to_pointer<bContext>(pycontext, RNA_Context);

  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %p", engine);

  /* Allow Blender to execute other Python scripts. */
  Py_BEGIN_ALLOW_THREADS;
  engine->render(context);
  Py_END_ALLOW_THREADS;

  Py_RETURN_NONE;
}

/* A Python value as a render setting. On an error (a number too large, a string that is not
 * UTF-8) the value is empty and the Python error is set: callers check `PyErr_Occurred()`. */
static pxr::VtValue get_setting_val(PyObject *pyval)
{
  pxr::VtValue val;
  if (PyBool_Check(pyval)) {
    val = Py_IsTrue(pyval);
  }
  else if (PyLong_Check(pyval)) {
    val = PyLong_AsLong(pyval);
  }
  else if (PyFloat_Check(pyval)) {
    val = PyFloat_AsDouble(pyval);
  }
  else if (PyUnicode_Check(pyval)) {
    const char *text = PyUnicode_AsUTF8(pyval);
    if (text) {
      val = std::string(text);
    }
  }
  else if (PyTuple_Check(pyval) && ELEM(PyTuple_GET_SIZE(pyval), 3, 4)) {
    /* USDNODES: a colour or vector setting (e.g. Cycles' `cycles:integrator:preview_color`), feature
     * "render_setting_vectors"; anything but numbers leaves the value empty, as before. */
    float values[4];
    const Py_ssize_t size = PyTuple_GET_SIZE(pyval);
    for (Py_ssize_t i = 0; i < size; i++) {
      PyObject *item = PyTuple_GET_ITEM(pyval, i);
      if (!PyFloat_Check(item) && !PyLong_Check(item)) {
        return val;
      }
      values[i] = float(PyFloat_AsDouble(item));
      if (PyErr_Occurred()) {
        return val;
      }
    }
    if (size == 3) {
      val = pxr::GfVec3f(values[0], values[1], values[2]);
    }
    else {
      val = pxr::GfVec4f(values[0], values[1], values[2], values[3]);
    }
  }
  return val;
}

static PyObject *engine_set_render_setting_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pyval;
  char *key;
  if (!PyArg_ParseTuple(args,
                        "O" /* `engine` */
                        "s" /* `key` */
                        "O" /* `value` */
                        ":engine_set_render_setting",
                        &pyengine,
                        &key,
                        &pyval))
  {
    return nullptr;
  }

  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }

  CLOG_DEBUG(LOG_HYDRA_RENDER, "Engine %p: %s", engine, key);
  const pxr::VtValue value = get_setting_val(pyval);
  if (PyErr_Occurred()) {
    return nullptr;
  }
  engine->set_render_setting(key, value);

  Py_RETURN_NONE;
}

/* USDNODES: a stage kept by an add-on in this engine's render index (plan 29 › A). The add-on
 * passes the id of the stage in USD's stage cache:
 * `pxr.UsdUtils.StageCache.Get().Insert(stage).ToLongInt()`; the engine keeps the stage alive. */
static PyObject *engine_stage_set_func(PyObject * /*self*/, PyObject *args, PyObject *kwds)
{
  static const char *keywords[] = {"engine",
                                   "key",
                                   "stage_cache_id",
                                   "root_matrix",
                                   "show_blender_scene",
                                   "draw_modes",
                                   nullptr};
  PyObject *pyengine, *pymatrix = Py_None;
  char *key;
  long stage_cache_id;
  int show_blender_scene = 0;
  int draw_modes = 1;
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "Osl|$Opp:engine_stage_set",
                                   const_cast<char **>(keywords),
                                   &pyengine,
                                   &key,
                                   &stage_cache_id,
                                   &pymatrix,
                                   &show_blender_scene,
                                   &draw_modes))
  {
    return nullptr;
  }

  /* 16 numbers in USD's order (row vectors: the translation is the last row). */
  pxr::GfMatrix4d matrix(1.0);
  if (pymatrix != Py_None) {
    double values[4][4];
    if (PyC_AsArray(values, sizeof(double), pymatrix, 16, &PyFloat_Type, "root_matrix") == -1) {
      return nullptr;
    }
    matrix.Set(values);
  }

  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  bool found;
  Py_BEGIN_ALLOW_THREADS;
  found = engine->stage_set(key,
                         stage_cache_id,
                         (pymatrix != Py_None) ? &matrix : nullptr,
                         show_blender_scene != 0,
                         draw_modes != 0);
  Py_END_ALLOW_THREADS;
  if (!found) {
    PyErr_Format(PyExc_ValueError,
                 "engine_stage_set: no stage with id %ld in pxr.UsdUtils.StageCache",
                 stage_cache_id);
    return nullptr;
  }
  Py_RETURN_NONE;
}

static PyObject *engine_stage_remove_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  char *key;
  if (!PyArg_ParseTuple(args, "Os:engine_stage_remove", &pyengine, &key)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  engine->stage_remove(key);
  Py_RETURN_NONE;
}

static PyObject *engine_stage_time_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  char *key;
  double time_code;
  if (!PyArg_ParseTuple(args, "Osd:engine_stage_time", &pyengine, &key, &time_code)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  if (!engine->stage_time(key, time_code)) {
    PyErr_Format(PyExc_KeyError, "engine_stage_time: no stage '%s'", key);
    return nullptr;
  }
  Py_RETURN_NONE;
}

/* USDNODES: whether the engine renders a kept stage's lights (a viewport's look, plan 29 › H). */
static PyObject *engine_stage_lights_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  char *key;
  int enabled;
  if (!PyArg_ParseTuple(args, "Osp:engine_stage_lights", &pyengine, &key, &enabled)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  if (!engine->stage_lights(key, enabled)) {
    PyErr_Format(PyExc_KeyError, "engine_stage_lights: no stage '%s'", key);
    return nullptr;
  }
  Py_RETURN_NONE;
}

/* USDNODES: how the viewport draws geometry, a Hydra repr ("smoothHull", "refinedWire",
 * "wireOnSurf", ...; plan 29 › H). Storm only. */
static PyObject *engine_set_repr_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  char *repr;
  if (!PyArg_ParseTuple(args, "Os:engine_set_repr", &pyengine, &repr)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  engine->set_repr(repr);
  Py_RETURN_NONE;
}

/* USDNODES: a render setting's value for Python: a bool, a number, a string or a tuple of 3 / 4
 * numbers; nullptr for any other type. */
static PyObject *setting_to_py(const pxr::VtValue &value)
{
  if (value.IsHolding<bool>()) {
    return PyBool_FromLong(value.UncheckedGet<bool>());
  }
  if (value.IsHolding<int>()) {
    return PyLong_FromLong(value.UncheckedGet<int>());
  }
  if (value.IsHolding<unsigned int>()) {
    return PyLong_FromUnsignedLong(value.UncheckedGet<unsigned int>());
  }
  if (value.IsHolding<int64_t>()) {
    return PyLong_FromLongLong(value.UncheckedGet<int64_t>());
  }
  if (value.IsHolding<float>()) {
    return PyFloat_FromDouble(value.UncheckedGet<float>());
  }
  if (value.IsHolding<double>()) {
    return PyFloat_FromDouble(value.UncheckedGet<double>());
  }
  if (value.IsHolding<std::string>()) {
    return PyUnicode_FromString(value.UncheckedGet<std::string>().c_str());
  }
  if (value.IsHolding<pxr::TfToken>()) {
    return PyUnicode_FromString(value.UncheckedGet<pxr::TfToken>().GetText());
  }
  if (value.IsHolding<pxr::GfVec3f>()) {
    const pxr::GfVec3f &v = value.UncheckedGet<pxr::GfVec3f>();
    return Py_BuildValue("(ddd)", double(v[0]), double(v[1]), double(v[2]));
  }
  return nullptr;
}

/* USDNODES: (key, name, default) of each of the delegate's settings whose default is a value
 * Python can hold (feature "render_setting_descriptors", USD Nodes plan 29 > I5). */
static PyObject *engine_render_setting_descriptors_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  if (!PyArg_ParseTuple(args, "O:engine_render_setting_descriptors", &pyengine)) {
    return nullptr;
  }
  const Engine *engine = engine_handle<const Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  PyObject *list = PyList_New(0);
  if (list == nullptr || engine == nullptr) {
    return list;
  }
  for (const pxr::HdRenderSettingDescriptor &descriptor : engine->render_setting_descriptors()) {
    PyObject *value = setting_to_py(descriptor.defaultValue);
    if (value == nullptr) {
      /* A type Python cannot hold, or text that is not UTF-8: the setting is left out. */
      PyErr_Clear();
      continue;
    }
    PyObject *item = Py_BuildValue(
        "(ssN)", descriptor.key.GetText(), descriptor.name.c_str(), value);
    if (item == nullptr) {
      PyErr_Clear(); /* a key or name that is not UTF-8 (`N` released `value`) */
      continue;
    }
    const int appended = PyList_Append(list, item);
    Py_DECREF(item);
    if (appended == -1) {
      Py_DECREF(list);
      return nullptr;
    }
  }
  return list;
}

/* USDNODES: the render tags drawn and picked — USD's purposes: "geometry" (default), "render",
 * "proxy", "guide" (plan 29 › H). */
/* USDNODES: the AOVs a viewport writes into the viewport compositor's passes: a dict of pass name
 * -> AOV name (USD Nodes plan 33 > E2, feature "viewport_aovs"). */
static PyObject *engine_viewport_aovs_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pyaovs;
  if (!PyArg_ParseTuple(args, "OO!:engine_viewport_aovs", &pyengine, &PyDict_Type, &pyaovs)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  if (engine == nullptr) {
    Py_RETURN_NONE;
  }
  Vector<std::pair<std::string, pxr::TfToken>> aovs;
  PyObject *pykey, *pyvalue;
  Py_ssize_t pos = 0;
  while (PyDict_Next(pyaovs, &pos, &pykey, &pyvalue)) {
    const char *name = PyUnicode_AsUTF8(pykey);
    const char *aov = PyUnicode_Check(pyvalue) ? PyUnicode_AsUTF8(pyvalue) : nullptr;
    if (name == nullptr || aov == nullptr) {
      if (!PyErr_Occurred()) {
        PyErr_SetString(PyExc_TypeError, "engine_viewport_aovs: {pass name: AOV name} strings");
      }
      return nullptr;
    }
    aovs.append({name, pxr::TfToken(aov)});
  }
  engine->set_viewport_aovs(std::move(aovs));
  Py_RETURN_NONE;
}

/* USDNODES: a scene's kept render engine freed (a persistent render job's, USD Nodes plan 33 > G1). */
static PyObject *render_job_free_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyscene;
  if (!PyArg_ParseTuple(args, "O:render_job_free", &pyscene)) {
    return nullptr;
  }
  const Scene *scene = pyrna_to_pointer<Scene>(pyscene, RNA_Scene);
  if (scene == nullptr) {
    PyErr_SetString(PyExc_TypeError, "render_job_free: a scene");
    return nullptr;
  }
  /* USDNODES: a render job may still use its kept engine after its completion callbacks ran (the engine's
   * RE_ENGINE_RENDERING flag is cleared before the job's thread is done with it): False, try again when it has ended. */
  if (G.is_rendering) {
    Py_RETURN_FALSE;
  }
  RE_FreePersistentData(scene);
  Py_RETURN_TRUE;
}

/* USDNODES: a running render job stops, as Esc stops it (a Live render restarted after an edit, USD
 * Nodes plan 33 > G1). */
static PyObject *render_job_stop_func(PyObject * /*self*/, PyObject * /*args*/)
{
  /* USDNODES: only a running render: a break left set would report the next job that ends as cancelled. */
  if (G.is_rendering) {
    G.is_break = true;
  }
  Py_RETURN_NONE;
}

static PyObject *engine_set_render_tags_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pytags;
  if (!PyArg_ParseTuple(args, "OO:engine_set_render_tags", &pyengine, &pytags)) {
    return nullptr;
  }
  PyObject *sequence = PySequence_Fast(pytags, "engine_set_render_tags: tags must be a sequence");
  if (sequence == nullptr) {
    return nullptr;
  }
  pxr::TfTokenVector tags;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(sequence); i++) {
    const char *text = PyUnicode_AsUTF8(PySequence_Fast_GET_ITEM(sequence, i));
    if (text == nullptr) {
      Py_DECREF(sequence);
      return nullptr;
    }
    tags.push_back(pxr::TfToken(text));
  }
  Py_DECREF(sequence);
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  engine->set_render_tags(tags);
  Py_RETURN_NONE;
}

/* USDNODES: a light at the camera, as usdview's default lighting (Storm; plan 29 › H). */
static PyObject *engine_headlight_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  int enabled;
  if (!PyArg_ParseTuple(args, "Op:engine_headlight", &pyengine, &enabled)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  engine->set_headlight(enabled);
  Py_RETURN_NONE;
}

/* USDNODES: the prim under a pixel (plan 29 › C): None, or (key, path, instance index, depth,
 * path in the render index). The matrices are 16 numbers each in USD's order (row vectors), as
 * `root_matrix`; `x` / `y` count from the lower left of an image of `width` x `height`. */
static PyObject *engine_pick_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pyview, *pyprojection;
  int x, y, width, height;
  if (!PyArg_ParseTuple(
          args, "OOOiiii:engine_pick", &pyengine, &pyview, &pyprojection, &x, &y, &width, &height))
  {
    return nullptr;
  }
  double view[4][4], projection[4][4];
  if (PyC_AsArray(view, sizeof(double), pyview, 16, &PyFloat_Type, "view_matrix") == -1 ||
      PyC_AsArray(
          projection, sizeof(double), pyprojection, 16, &PyFloat_Type, "projection_matrix") == -1)
  {
    return nullptr;
  }

  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  Engine::PickResult result;
  bool picked;
  Py_BEGIN_ALLOW_THREADS;
  picked = engine->pick(
      pxr::GfMatrix4d(view), pxr::GfMatrix4d(projection), x, y, width, height, result);
  Py_END_ALLOW_THREADS;
  if (!picked) {
    Py_RETURN_NONE;
  }
  /* USDNODES: the instancing levels, outermost first (feature "pick_instancers"). */
  PyObject *instancers = PyTuple_New(result.instancers.size());
  for (const int64_t i : result.instancers.index_range()) {
    PyTuple_SET_ITEM(instancers,
                     i,
                     Py_BuildValue("(si)",
                                   result.instancers[i].first.c_str(),
                                   result.instancers[i].second));
  }
  return Py_BuildValue("(ssifsN)",
                       result.key.c_str(),
                       result.path.c_str(),
                       result.instance_index,
                       result.depth,
                       result.render_path.c_str(),
                       instancers);
}

/* USDNODES: the prims of a kept stage the renderer highlights (plan 29 › C): a sequence of their
 * paths in the stage, empty for none. */
static PyObject *engine_selection_set_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pypaths;
  char *key;
  if (!PyArg_ParseTuple(args, "OsO:engine_selection_set", &pyengine, &key, &pypaths)) {
    return nullptr;
  }
  PyObject *sequence = PySequence_Fast(pypaths, "engine_selection_set: paths must be a sequence");
  if (sequence == nullptr) {
    return nullptr;
  }
  pxr::SdfPathVector paths;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(sequence); i++) {
    const char *text = PyUnicode_AsUTF8(PySequence_Fast_GET_ITEM(sequence, i));
    if (text == nullptr || !pxr::SdfPath::IsValidPathString(text)) {
      Py_DECREF(sequence);
      if (!PyErr_Occurred()) {
        PyErr_Format(PyExc_ValueError, "engine_selection_set: '%s' is not a prim path", text);
      }
      return nullptr;
    }
    paths.push_back(pxr::SdfPath(text));
  }
  Py_DECREF(sequence);
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  if (!engine->selection_set(key, paths)) {
    PyErr_Format(PyExc_KeyError, "engine_selection_set: no stage '%s'", key);
    return nullptr;
  }
  Py_RETURN_NONE;
}

/* USDNODES: point instancers of a kept stage drawn in part (plan 34 › G): {path: share}, the others
 * whole. */
static PyObject *engine_stage_shares_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine, *pyshares;
  char *key;
  if (!PyArg_ParseTuple(args, "OsO!:engine_stage_shares", &pyengine, &key, &PyDict_Type, &pyshares)) {
    return nullptr;
  }
  std::map<pxr::SdfPath, double> shares;
  PyObject *pypath, *pyshare;
  Py_ssize_t pos = 0;
  while (PyDict_Next(pyshares, &pos, &pypath, &pyshare)) {
    const char *text = PyUnicode_AsUTF8(pypath);
    const double share = PyFloat_AsDouble(pyshare);
    if (PyErr_Occurred()) {
      return nullptr;
    }
    if (!pxr::SdfPath::IsValidPathString(text)) {
      PyErr_Format(PyExc_ValueError, "engine_stage_shares: '%s' is not a prim path", text);
      return nullptr;
    }
    shares[pxr::SdfPath(text)] = share;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  if (!engine->stage_shares(key, shares)) {
    PyErr_Format(PyExc_KeyError, "engine_stage_shares: no stage '%s'", key);
    return nullptr;
  }
  Py_RETURN_NONE;
}

/* USDNODES: ask the engine to make picking possible (plan 29 › C). Storm always can: True. Other
 * render delegates render their id AOVs from now on, which costs memory; False the first time —
 * the ids are in the image after the next draws — and True afterwards. */
static PyObject *engine_pick_enable_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pyengine;
  if (!PyArg_ParseTuple(args, "O:engine_pick_enable", &pyengine)) {
    return nullptr;
  }
  Engine *engine = engine_handle<Engine>(pyengine);
  if (engine == nullptr) {
    return nullptr;
  }
  return PyBool_FromLong(engine->pick_ids_enable());
}

static PyObject *cache_or_get_image_file_func(PyObject * /*self*/, PyObject *args)
{
  PyObject *pycontext, *pyimage;
  if (!PyArg_ParseTuple(args,
                        "O" /* `context` */
                        "O" /* `image` */
                        ":cache_or_get_image_file",
                        &pycontext,
                        &pyimage))
  {
    return nullptr;
  }

  bContext *context = static_cast<bContext *>(PyLong_AsVoidPtr(pycontext));
  Image *image = static_cast<Image *>(PyLong_AsVoidPtr(pyimage));

  std::string image_path = io::hydra::cache_or_get_image_file(
      CTX_data_main(context), CTX_data_scene(context), image, nullptr);
  return PyC_UnicodeFromStdStr(image_path);
}

static PyMethodDef methods[] = {
    {"engine_create", engine_create_func, METH_VARARGS, ""},
    {"engine_free", engine_free_func, METH_VARARGS, ""},
    {"engine_update", engine_update_func, METH_VARARGS, ""},
    {"engine_render", engine_render_func, METH_VARARGS, ""},
    {"engine_view_draw", engine_view_draw_func, METH_VARARGS, ""},
    {"engine_set_render_setting", engine_set_render_setting_func, METH_VARARGS, ""},
    {"engine_stage_set",
     reinterpret_cast<PyCFunction>(engine_stage_set_func),
     METH_VARARGS | METH_KEYWORDS,
     ""},
    {"engine_stage_remove", engine_stage_remove_func, METH_VARARGS, ""},
    {"engine_stage_time", engine_stage_time_func, METH_VARARGS, ""},
    {"engine_stage_lights", engine_stage_lights_func, METH_VARARGS, ""}, /* USDNODES */
    {"engine_set_repr", engine_set_repr_func, METH_VARARGS, ""},         /* USDNODES */
    {"engine_headlight", engine_headlight_func, METH_VARARGS, ""},       /* USDNODES */
    {"engine_set_render_tags", engine_set_render_tags_func, METH_VARARGS, ""}, /* USDNODES */
    {"engine_viewport_aovs", engine_viewport_aovs_func, METH_VARARGS, ""},
    {"render_job_free", render_job_free_func, METH_VARARGS, ""},
    {"render_job_stop", render_job_stop_func, METH_NOARGS, ""},
    {"engine_render_setting_descriptors",
     engine_render_setting_descriptors_func,
     METH_VARARGS,
     ""}, /* USDNODES */
    {"engine_pick", engine_pick_func, METH_VARARGS, ""},
    {"engine_pick_enable", engine_pick_enable_func, METH_VARARGS, ""},
    {"engine_selection_set", engine_selection_set_func, METH_VARARGS, ""},
    {"engine_stage_shares", engine_stage_shares_func, METH_VARARGS, ""}, /* USDNODES */

    {"cache_or_get_image_file", cache_or_get_image_file_func, METH_VARARGS, ""},

    {nullptr, nullptr, 0, nullptr},
};

static PyModuleDef module = {
    PyModuleDef_HEAD_INIT,
    "_bpy_hydra",
    "Hydra render API",
    -1,
    methods,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

}  // namespace render::hydra

PyObject *BPyInit_hydra();

PyObject *BPyInit_hydra()
{
  PyObject *mod = PyModule_Create(&render::hydra::module);

  /* USDNODES: the native USD features of this build, by name (USD Nodes plan 29, ADR 0085). Add-ons
   * ask `"name" in _bpy_hydra.features` instead of checking versions; official Blender has no such
   * attribute. A name is added by the commit that adds the feature. */
  PyObject *features = PyFrozenSet_New(nullptr);
  for (const char *name : {"stage",
                           "viewport_depth",
                           "pick",
                           "selection",
                           "tree_view",
                           "stage_editor",
                           "cycles_usd_proxies",
                           "viewport_engine",
                           "viewport_looks",
                           "render_tags",
                           "pick_instancers",
                           "stage_draw_modes",
                           "stage_shares",
                           "checked_handles",
                           "render_setting_vectors",
                           "engine_create_settings",
                           "render_setting_descriptors",
                           "viewport_only_engines",
                           "render_job",
                           "usd_render_node",
                           "render_job_effects",
                           "render_job_output",
                           "viewport_aovs",
                           "render_job_persistent",
                           "stage_first_frame"}) {
    PyObject *item = PyUnicode_FromString(name);
    PySet_Add(features, item);
    Py_DECREF(item);
  }
  PyModule_AddObject(mod, "features", features);

  return mod;
}

}  // namespace blender
