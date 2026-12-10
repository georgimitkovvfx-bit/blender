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
 *   (`children()`'s `selected`). `_bpy_tree_view.multiselect` says this Blender has it;
 * - `drop(dragged_id, target_id, location)` and `drop_tooltip(dragged_id, target_id, location)`:
 *   rows can be dragged onto rows of the same view. `drop_tooltip` says what a drop would do, ""
 *   when it cannot be dropped there (location "" while Blender only asks whether at all);
 *   `drop` does it. Locations are "INTO", and "BEFORE" / "AFTER" when the delegate has
 *   `reorder = True`. A drag carries the row's id as a string (`WM_DRAG_PYTHON_VIEW_ITEM`) marked with the
 *   view's name, so other strings and other views' rows are not taken. `_bpy_tree_view.drag_drop`
 *   says this Blender has it.
 * `_bpy_tree_view.viewport_drop(operator)`: a row dragged into a 3D viewport and dropped there runs
 * the operator (an add-on's, by its `bl_idname`) with its string properties `view` and `row` set to
 * the dragged view's name and the row's id, invoked where it was dropped (the event's mouse is the
 * drop's). Asked once per operator; the drop box stays when the operator goes and works again when
 * it is registered again (Blender looks operators up by name).
 * `_bpy_tree_view.node_editor_drop(operator)`: the same for a row dropped in a node editor (the
 * operator finds the node under the drop itself).
 * - `rename(id, new_name)`: rows can be renamed in place (double-click, F2), as Blender's own tree
 *   views; it returns whether the row was renamed. `_bpy_tree_view.rename` says this Blender has it.
 * A row's label names it among its siblings (as a prim's name does): Blender matches the rows of
 * one draw with those of the last by it.
 */

#include <Python.h>

#include <cstring>
#include <memory>
#include <string>

#include "BLI_set.hh"

#include "BKE_context.hh"
#include "BKE_screen.hh"

#include "DNA_screen_types.h"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "UI_interface.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"
#include "UI_tree_view.hh"

#include "MEM_guardedalloc.h"

#include "WM_api.hh"
#include "WM_types.hh"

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
 * context as scripts find it.
 *
 * A delegate's callback may free the row that calls it (a redraw from inside, an operator that rebuilds the
 * region): each callback reads what it needs of its row before calling and touches nothing of it after, and the
 * bound method keeps the delegate alive during the call (USD Nodes plan 37 > E13). */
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

/* Marks a drag of a Python tree view's row: then the view's name and the row's id, a line each. */
constexpr const char *DRAG_MARK = "_bpy_tree_view\n";

std::string drag_payload(const std::string &view_name, const std::string &id)
{
  return std::string(DRAG_MARK) + view_name + "\n" + id;
}

/* The id of a row of the view named `view_name` that `drag` carries, if it carries one. */
std::optional<std::string> dragged_id(const wmDrag &drag, const std::string &view_name)
{
  if (drag.type != WM_DRAG_PYTHON_VIEW_ITEM) {
    return std::nullopt;
  }
  const std::string &payload = *static_cast<const std::string *>(drag.poin);
  const std::string head = std::string(DRAG_MARK) + view_name + "\n";
  if (payload.compare(0, head.size(), head) != 0) {
    return std::nullopt;
  }
  return payload.substr(head.size());
}

const char *location_name(const ui::DropLocation location)
{
  switch (location) {
    case ui::DropLocation::Into:
      return "INTO";
    case ui::DropLocation::Before:
      return "BEFORE";
    case ui::DropLocation::After:
      return "AFTER";
  }
  return "";
}

class PyDragController : public ui::AbstractViewItemDragController {
 private:
  std::string payload_;

 public:
  PyDragController(ui::AbstractView &view, std::string payload)
      : AbstractViewItemDragController(view), payload_(std::move(payload))
  {
  }

  std::optional<eWM_DragDataType> get_drag_type() const override
  {
    return WM_DRAG_PYTHON_VIEW_ITEM;
  }

  void *create_drag_data() const override
  {
    /* Freed by the window manager with the drag (`MEM_delete` of a `std::string`). */
    return MEM_new<std::string>(__func__, payload_);
  }
};

class PyDropTarget : public ui::TreeViewItemDropTarget {
 private:
  PyTreeView &view_;
  std::string id_;

 public:
  PyDropTarget(ui::AbstractTreeViewItem &item,
               PyTreeView &view,
               std::string id,
               const ui::DropBehavior behavior)
      : TreeViewItemDropTarget(item, behavior), view_(view), id_(std::move(id))
  {
  }

  bool can_drop(const wmDrag &drag, const char ** /*r_disabled_hint*/) const override;
  std::string drop_tooltip(const ui::DragInfo &drag_info) const override;
  bool on_drop(bContext *C, const ui::DragInfo &drag_info) const override;

 private:
  /* The delegate's `drop_tooltip()`, "" when it says no or fails. */
  std::string tooltip(const std::string &dragged, const char *location) const;
};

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
  bool supports_renaming() const override;
  bool rename(const bContext &C, StringRefNull new_name) override;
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
    /* Blender keeps the active row selected: the delegate hears of it through set_selected() when it did not say
     * so itself, rather than holding a selection the view does not show (USD Nodes plan 37 > E13). */
    return active_ || selected_;
  }

  void set_selected(bool select) override;
  std::unique_ptr<ui::AbstractViewItemDragController> create_drag_controller() const override;
  std::unique_ptr<ui::TreeViewItemDropTarget> create_drop_target() override;
};

class PyTreeView : public ui::AbstractTreeView {
 private:
  /* Owned. */
  PyObject *delegate_;
  /* Of the draw that builds the tree; not kept for later. */
  const bContext *draw_context_ = nullptr;
  std::string name_;
  bool drag_drop_ = false;
  bool reorder_ = false;

 public:
  PyTreeView(PyObject *delegate, const bContext *C, std::string name)
      : delegate_(delegate), draw_context_(C), name_(std::move(name))
  {
    Py_INCREF(delegate_);
    if (PyObject_HasAttrString(delegate_, "set_selected")) {
      allow_multiselect_items();
      allow_box_select();
    }
    drag_drop_ = PyObject_HasAttrString(delegate_, "drop") &&
                 PyObject_HasAttrString(delegate_, "drop_tooltip");
    if (drag_drop_) {
      PyObject *reorder = PyObject_GetAttrString(delegate_, "reorder");
      reorder_ = reorder != nullptr && PyObject_IsTrue(reorder) == 1;
      Py_XDECREF(reorder);
      PyErr_Clear();
    }
  }

  const std::string &name() const
  {
    return name_;
  }

  bool drag_drop() const
  {
    return drag_drop_;
  }

  bool reorder() const
  {
    return reorder_;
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
    add_children(*this, "", 0);
  }

 private:
  /* Deeper than any real hierarchy: a delegate whose rows contain themselves (a row its own descendant, expanded)
   * would recurse until the stack ends (USD Nodes plan 37 > E13). */
  static constexpr int MAX_DEPTH = 256;

  void add_children(ui::TreeViewItemContainer &parent, const char *parent_id, const int depth)
  {
    if (depth >= MAX_DEPTH) {
      PyErr_Format(PyExc_RecursionError,
                   "tree view: rows nested deeper than %d (does a row contain itself?)",
                   MAX_DEPTH);
      report_error();
      return;
    }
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
          selected != 0);
      if (has_children) {
        if (expanded) {
          /* `id` belongs to `rows`, which lives until this loop ends. */
          add_children(item, id, depth + 1);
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
  if (layout == nullptr) {
    report_error();
    row.label(label_, ICON_ERROR);
    return;
  }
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

bool PyTreeItem::supports_renaming() const
{
  const PyGILState_STATE gilstate = PyGILState_Ensure();
  const bool supported = PyObject_HasAttrString(view_.delegate(), "rename");
  PyGILState_Release(gilstate);
  return supported;
}

bool PyTreeItem::rename(const bContext &C, StringRefNull new_name)
{
  const EventScope scope(const_cast<bContext &>(C));
  PyObject *result = PyObject_CallMethod(
      view_.delegate(), "rename", "ss", id_.c_str(), new_name.c_str());
  const bool renamed = result != nullptr && PyObject_IsTrue(result) == 1;
  Py_XDECREF(result);
  return renamed;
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

std::unique_ptr<ui::AbstractViewItemDragController> PyTreeItem::create_drag_controller() const
{
  if (!view_.drag_drop()) {
    return {};
  }
  return std::make_unique<PyDragController>(view_, drag_payload(view_.name(), id_));
}

std::unique_ptr<ui::TreeViewItemDropTarget> PyTreeItem::create_drop_target()
{
  if (!view_.drag_drop()) {
    return {};
  }
  return std::make_unique<PyDropTarget>(
      *this,
      view_,
      id_,
      view_.reorder() ? ui::DropBehavior::ReorderAndInsert : ui::DropBehavior::Insert);
}

std::string PyDropTarget::tooltip(const std::string &dragged, const char *location) const
{
  const PyGILState_STATE gilstate = PyGILState_Ensure();
  std::string text;
  PyObject *result = PyObject_CallMethod(
      view_.delegate(), "drop_tooltip", "sss", dragged.c_str(), id_.c_str(), location);
  if (result != nullptr && PyUnicode_Check(result)) {
    if (const char *utf8 = PyUnicode_AsUTF8(result)) {
      text = utf8;
    }
  }
  Py_XDECREF(result);
  report_error();
  PyGILState_Release(gilstate);
  return text;
}

bool PyDropTarget::can_drop(const wmDrag &drag, const char ** /*r_disabled_hint*/) const
{
  const std::optional<std::string> dragged = dragged_id(drag, view_.name());
  return dragged && !tooltip(*dragged, "").empty();
}

std::string PyDropTarget::drop_tooltip(const ui::DragInfo &drag_info) const
{
  const std::optional<std::string> dragged = dragged_id(drag_info.drag_data, view_.name());
  return dragged ? tooltip(*dragged, location_name(drag_info.drop_location)) : "";
}

bool PyDropTarget::on_drop(bContext *C, const ui::DragInfo &drag_info) const
{
  const std::optional<std::string> dragged = dragged_id(drag_info.drag_data, view_.name());
  if (!dragged || C == nullptr) {
    return false;
  }
  const EventScope scope(*C);
  PyObject *result = PyObject_CallMethod(view_.delegate(),
                                         "drop",
                                         "sss",
                                         dragged->c_str(),
                                         id_.c_str(),
                                         location_name(drag_info.drop_location));
  const bool done = result != nullptr && PyObject_IsTrue(result) == 1;
  Py_XDECREF(result);
  return done;
}

void PyTreeItem::build_context_menu(bContext &C, ui::Layout &column) const
{
  const EventScope scope(C);
  if (PyObject_HasAttrString(view_.delegate(), "context_menu")) {
    PyObject *layout = py_layout(&C, column);
    if (layout == nullptr) {
      report_error();
      return;
    }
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
  /* The view's state (scroll, height) is stored by name in a `uiViewStateLink::idname` (63 bytes): a longer name
   * never finds its state, and a new one is saved with the file at every redraw; an empty one asserts (USD Nodes
   * plan 37 > E1). */
  const size_t name_length = strlen(name);
  if (name_length == 0 || name_length >= sizeof(uiViewStateLink::idname)) {
    PyErr_Format(PyExc_ValueError,
                 "template: the name must be 1 to %d bytes, not %d",
                 int(sizeof(uiViewStateLink::idname) - 1),
                 int(name_length));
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

  auto view = std::make_unique<PyTreeView>(delegate, C, name);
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

bool viewport_drop_poll(bContext * /*C*/, wmDrag *drag, const wmEvent * /*event*/)
{
  if (drag->type != WM_DRAG_PYTHON_VIEW_ITEM) {
    return false;
  }
  const std::string &payload = *static_cast<const std::string *>(drag->poin);
  return payload.compare(0, strlen(DRAG_MARK), DRAG_MARK) == 0;
}

void viewport_drop_copy(bContext * /*C*/, wmDrag *drag, wmDropBox *drop)
{
  const std::string &payload = *static_cast<const std::string *>(drag->poin);
  const std::string rest = payload.substr(strlen(DRAG_MARK));
  const size_t line = rest.find('\n');
  if (line == std::string::npos) {
    return;
  }
  if (RNA_struct_find_property(drop->ptr, "view")) {
    RNA_string_set(drop->ptr, "view", rest.substr(0, line).c_str());
  }
  if (RNA_struct_find_property(drop->ptr, "row")) {
    RNA_string_set(drop->ptr, "row", rest.substr(line + 1).c_str());
  }
}

/* A drop box running operator `idname` for rows dropped in the main region of an editor, once. */
void add_row_drop(const char *map_name, const int space_type, const char *idname)
{
  static Set<std::string> added;
  if (added.add(std::string(map_name) + "\n" + idname)) {
    ListBaseT<wmDropBox> *dropboxes = WM_dropboxmap_find(map_name, space_type, RGN_TYPE_WINDOW);
    WM_dropbox_add(dropboxes, idname, viewport_drop_poll, viewport_drop_copy, nullptr, nullptr);
  }
}

PyObject *viewport_drop_func(PyObject * /*self*/, PyObject *args)
{
  const char *idname = nullptr;
  if (!PyArg_ParseTuple(args, "s:viewport_drop", &idname)) {
    return nullptr;
  }
  add_row_drop("View3D", SPACE_VIEW3D, idname);
  Py_RETURN_NONE;
}

PyObject *node_editor_drop_func(PyObject * /*self*/, PyObject *args)
{
  const char *idname = nullptr;
  if (!PyArg_ParseTuple(args, "s:node_editor_drop", &idname)) {
    return nullptr;
  }
  add_row_drop("Node Editor", SPACE_NODE, idname);
  Py_RETURN_NONE;
}

PyMethodDef methods[] = {
    {"template", reinterpret_cast<PyCFunction>(template_func), METH_VARARGS | METH_KEYWORDS, ""},
    {"viewport_drop", viewport_drop_func, METH_VARARGS, ""},
    {"node_editor_drop", node_editor_drop_func, METH_VARARGS, ""},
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
    PyModule_AddObjectRef(mod, "drag_drop", Py_True);
    PyModule_AddObjectRef(mod, "rename", Py_True);
  }
  return mod;
}

}  // namespace blender
