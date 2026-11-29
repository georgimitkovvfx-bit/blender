/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup pythonintern
 *
 * USDNODES: Blender's tree view for Python (USD Nodes plan 29 › D, ADR 0085): module
 * `_bpy_tree_view`.
 *
 * `ui::AbstractTreeView` (asset catalogs, bone collections, shape keys ...) has no Python side: an
 * add-on can only fake a tree with a flat `UIList`. Here a Python object answers what the children
 * of a row are and Blender does the rest: indentation, expanding, scrolling, the active row,
 * keyboard, context menus.
 *
 *   _bpy_tree_view.template(layout, name, delegate, rows=10)
 *
 * `delegate` has
 * - `children(parent_id)` -> sequence of `(id, label, has_children, expanded, active[, selected])`;
 *   the roots are the children of `""`. Asked for the roots and for every *expanded* row only, at each draw:
 *   a tree of a million rows costs what is open, not what exists.
 * and may have
 * - `draw_row(layout, id)`: the row's own layout instead of its label;
 * - `set_expanded(id, expanded)`: a row was opened or closed (the delegate owns that state);
 * - `activate(id)`: a row was clicked;
 * - `context_menu(layout, id)`: fills the row's context menu;
 * - `set_selected(id, selected)`: rows can be selected together (Ctrl / Shift click, box select
 *   with B or a drag): Blender changed a row's selection, the delegate owns that state
 *   (`children()`'s `selected`). `_bpy_tree_view.multiselect` says this Blender has it.
 * A row's label names it among its siblings (as a prim's name does): Blender matches the rows of
 * one draw with those of the last by it.
 */

#include <Python.h>

#include <memory>
#include <string>

#include "BKE_context.hh"
#include "BKE_screen.hh"

#include "DNA_screen_types.h"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "UI_interface.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"
#include "UI_tree_view.hh"

#include "bpy_capi_utils.hh"
#include "bpy_rna.hh"
#include "bpy_tree_view.hh"

namespace blender {

namespace {

/* A layout as Python sees it. */
PyObject *py_layout(const bContext *C, ui::Layout &layout)
{
  bScreen *screen = C ? CTX_wm_screen(C) : nullptr;
  PointerRNA ptr = RNA_pointer_create_discrete(screen ? &screen->id : nullptr, RNA_UILayout, &layout);
  return pyrna_struct_CreatePyObject(&ptr);
}

/* A Python error in a delegate must not stop the interface: it is printed, the row stays plain. */
void report_error()
{
  if (PyErr_Occurred()) {
    PyErr_Print();
    PyErr_Clear();
  }
}

/* Python for a call that comes from an event, not from a script's draw: the lock, and Blender's
 * context as scripts find it. */
class EventScope {
 private:
  bContext *C_;
  PyGILState_STATE gilstate_;

 public:
  EventScope(bContext &C) : C_(&C)
  {
    bpy_context_set(C_, &gilstate_);
  }
  ~EventScope()
  {
    report_error();
    bpy_context_clear(C_, &gilstate_);
  }
};

class PyTreeView;

/* Keeps a closed row with children openable: Blender shows the arrow of rows that have child
 * items, and the real children are only asked for once the row is open. */
class PlaceholderItem : public ui::AbstractTreeViewItem {
 public:
  PlaceholderItem()
  {
    label_ = "...";
  }
  void build_row(ui::Layout &row) override
  {
    row.label(label_, ICON_NONE);
  }
};

class PyTreeItem : public ui::AbstractTreeViewItem {
 private:
  PyTreeView &view_;
  std::string id_;
  bool has_children_;
  bool expanded_;
  bool active_;
  /* As the delegate said, and as changes were told to it. */
  bool selected_;

 public:
  PyTreeItem(PyTreeView &view,
             std::string id,
             const char *label,
             const bool has_children,
             const bool expanded,
             const bool active,
             const bool selected)
      : view_(view),
        id_(std::move(id)),
        has_children_(has_children),
        expanded_(expanded),
        active_(active),
        selected_(selected)
  {
    label_ = label;
  }

  void build_row(ui::Layout &row) override;
  void on_collapse_change(bContext &C, bool is_collapsed) override;
  void on_activate(bContext &C) override;
  void build_context_menu(bContext &C, ui::Layout &column) const override;

  std::optional<bool> should_be_collapsed() const override
  {
    if (!has_children_) {
      return std::nullopt;
    }
    return !expanded_;
  }

  std::optional<bool> should_be_active() const override
  {
    return active_;
  }

  std::optional<bool> should_be_selected() const override
  {
    return selected_;
  }

  void set_selected(bool select) override;
};

class PyTreeView : public ui::AbstractTreeView {
 private:
  /* Owned. */
  PyObject *delegate_;
  /* Of the draw that builds the tree; not kept for later. */
  const bContext *draw_context_ = nullptr;

 public:
  PyTreeView(PyObject *delegate, const bContext *C) : delegate_(delegate), draw_context_(C)
  {
    Py_INCREF(delegate_);
    if (PyObject_HasAttrString(delegate_, "set_selected")) {
      allow_multiselect_items();
    }
  }

  ~PyTreeView() override
  {
    /* Blender frees a view with its block, at any time. */
    const PyGILState_STATE gilstate = PyGILState_Ensure();
    Py_DECREF(delegate_);
    PyGILState_Release(gilstate);
  }

  PyObject *delegate() const
  {
    return delegate_;
  }

  const bContext *draw_context() const
  {
    return draw_context_;
  }

  void draw_done()
  {
    draw_context_ = nullptr;
  }

  void build_tree() override
  {
    add_children(*this, "");
  }

 private:
  void add_children(ui::TreeViewItemContainer &parent, const char *parent_id)
  {
    PyObject *children = PyObject_CallMethod(delegate_, "children", "s", parent_id);
    PyObject *rows = children ? PySequence_Fast(children, "children() must return a sequence") :
                                nullptr;
    Py_XDECREF(children);
    if (rows == nullptr) {
      report_error();
      return;
    }
    for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(rows); i++) {
      const char *id, *label;
      int has_children = 0, expanded = 0, active = 0, selected = 0;
      if (!PyArg_ParseTuple(PySequence_Fast_GET_ITEM(rows, i),
                            "ss|pppp:children() row",
                            &id,
                            &label,
                            &has_children,
                            &expanded,
                            &active,
                            &selected))
      {
        report_error();
        continue;
      }
      PyTreeItem &item = parent.add_tree_item<PyTreeItem>(
          *this,
          std::string(id),
          label,
          has_children != 0,
          expanded != 0,
          active != 0,
          active != 0 || selected != 0);
      if (has_children) {
        if (expanded) {
          /* `id` belongs to `rows`, which lives until this loop ends. */
          add_children(item, id);
        }
        else {
          item.add_tree_item<PlaceholderItem>();
        }
      }
    }
    Py_DECREF(rows);
  }
};

void PyTreeItem::build_row(ui::Layout &row)
{
  PyObject *delegate = view_.delegate();
  if (!PyObject_HasAttrString(delegate, "draw_row")) {
    row.label(label_, ICON_NONE);
    return;
  }
  PyObject *layout = py_layout(view_.draw_context(), row);
  PyObject *result = PyObject_CallMethod(delegate, "draw_row", "Os", layout, id_.c_str());
  if (result == nullptr) {
    report_error();
    row.label(label_, ICON_ERROR);
  }
  Py_XDECREF(result);
  Py_DECREF(layout);
}

void PyTreeItem::on_collapse_change(bContext &C, const bool is_collapsed)
{
  const EventScope scope(C);
  if (PyObject_HasAttrString(view_.delegate(), "set_expanded")) {
    Py_XDECREF(PyObject_CallMethod(
        view_.delegate(), "set_expanded", "sO", id_.c_str(), is_collapsed ? Py_False : Py_True));
  }
}

void PyTreeItem::on_activate(bContext &C)
{
  const EventScope scope(C);
  if (PyObject_HasAttrString(view_.delegate(), "activate")) {
    Py_XDECREF(PyObject_CallMethod(view_.delegate(), "activate", "s", id_.c_str()));
  }
}

void PyTreeItem::set_selected(const bool select)
{
  ui::AbstractTreeViewItem::set_selected(select);
  /* Blender also sets every row's state from `should_be_selected()` while building, and clears
   * rows that were never selected: the delegate hears only of changes. No context here (it may come
   * from a draw or an operator): the delegate must not need one. */
  if (select == selected_ || !view_.is_multiselect_supported()) {
    return;
  }
  selected_ = select;
  const PyGILState_STATE gilstate = PyGILState_Ensure();
  Py_XDECREF(PyObject_CallMethod(
      view_.delegate(), "set_selected", "sO", id_.c_str(), select ? Py_True : Py_False));
  report_error();
  PyGILState_Release(gilstate);
}

void PyTreeItem::build_context_menu(bContext &C, ui::Layout &column) const
{
  const EventScope scope(C);
  if (PyObject_HasAttrString(view_.delegate(), "context_menu")) {
    PyObject *layout = py_layout(&C, column);
    Py_XDECREF(PyObject_CallMethod(view_.delegate(), "context_menu", "Os", layout, id_.c_str()));
    Py_DECREF(layout);
  }
}

PyObject *template_func(PyObject * /*self*/, PyObject *args, PyObject *kwds)
{
  static const char *keywords[] = {"layout", "name", "delegate", "rows", nullptr};
  PyObject *pylayout, *delegate;
  const char *name;
  int rows = 10;
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OsO|i:template",
                                   const_cast<char **>(keywords),
                                   &pylayout,
                                   &name,
                                   &delegate,
                                   &rows))
  {
    return nullptr;
  }
  const PointerRNA *layout_ptr = pyrna_struct_as_ptr(pylayout, RNA_UILayout);
  if (layout_ptr == nullptr) {
    return nullptr;
  }
  if (!PyObject_HasAttrString(delegate, "children")) {
    PyErr_SetString(PyExc_TypeError, "template: the delegate needs a children(parent_id) method");
    return nullptr;
  }
  bContext *C = BPY_context_get();
  if (C == nullptr) {
    PyErr_SetString(PyExc_RuntimeError, "template: only while Blender draws its interface");
    return nullptr;
  }
  ui::Layout &layout = *static_cast<ui::Layout *>(layout_ptr->data);

  auto view = std::make_unique<PyTreeView>(delegate, C);
  PyTreeView *py_view = view.get();
  ui::AbstractTreeView *tree_view = ui::block_add_view(*layout.block(), name, std::move(view));
  tree_view->set_default_rows(std::max(1, rows));
  ui::TreeViewBuilder::build_tree_view(*C, *tree_view, layout);
  py_view->draw_done();
  if (PyErr_Occurred()) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

PyMethodDef methods[] = {
    {"template", reinterpret_cast<PyCFunction>(template_func), METH_VARARGS | METH_KEYWORDS, ""},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef module = {
    PyModuleDef_HEAD_INIT,
    "_bpy_tree_view",
    "Blender's tree view, driven by a Python object",
    -1,
    methods,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

}  // namespace

PyObject *BPyInit_tree_view()
{
  PyObject *mod = PyModule_Create(&module);
  /* Rows may be selected together (`set_selected`, the rows' `selected`): add-ons ask before using it. */
  if (mod != nullptr) {
    PyModule_AddObjectRef(mod, "multiselect", Py_True);
  }
  return mod;
}

}  // namespace blender
