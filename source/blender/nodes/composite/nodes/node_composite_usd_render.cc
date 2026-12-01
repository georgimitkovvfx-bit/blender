/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* USDNODES: the USD Render compositor node (USD Nodes plan 33 > D1, ADR 0090).
 *
 * A USD Nodes Render node's render in the compositor: one output per pass of the render's view
 * layer, as the add-on describes them, read from the Render Result like the Render Layers node's
 * passes. Render Layers declares its outputs from the scene's render engine; a USD Nodes render job
 * renders with an engine of its own, so this node is told its passes instead, in two ID properties
 * the add-on sets (no DNA):
 *   `usdnodes_view_layer`  the view layer the Render node's pass renders into;
 *   `usdnodes_passes`      "name:channels:kind,…" (kind VALUE, COLOR or VECTOR), in order;
 *   `usdnodes_image`       optional, an image: a frame of the job cache (a multilayer EXR, another shot's
 *                          or frame's render, plan 33 > D4) read instead of the Render Result — its layer
 *                          named as the view layer, as the Image node reads a multilayer image.
 * The beauty, Combined, is the "Image" output and comes with "Alpha", as Render Layers'. */

#include <algorithm>
#include <string>

#include "BKE_idprop.hh"
#include "BKE_image.hh"

#include "BLI_listbase.hh"

#include "DNA_image_types.h"
#include "DNA_layer_types.h"
#include "DNA_scene_types.h"

#include "RE_pipeline.h"

#include "COM_algorithm_extract_alpha.hh"
#include "COM_node_operation.hh"
#include "COM_utilities.hh"

#include "node_composite_util.hh"

namespace blender::nodes::node_composite_usd_render_cc {

struct DeclaredPass {
  std::string name;
  int channels = 4;
  std::string kind = "COLOR";
};

/* The cached frame the node reads instead of the Render Result, if the add-on set one. */
static Image *cached_image(const bNode &node)
{
  const IDProperty *prop = node.prop ? IDP_GetPropertyFromGroup(node.prop, "usdnodes_image") :
                                       nullptr;
  if (!prop || prop->type != IDP_ID) {
    return nullptr;
  }
  ID *id = IDP_ID_get(prop);
  return (id && GS(id->name) == ID_IM) ? reinterpret_cast<Image *>(id) : nullptr;
}

static std::string string_property(const bNode &node, const char *name)
{
  const IDProperty *prop = node.prop ? IDP_GetPropertyFromGroup(node.prop, name) : nullptr;
  return (prop && prop->type == IDP_STRING) ? std::string(IDP_string_get(prop)) : std::string();
}

/* The add-on's pass list: "name:channels:kind" items separated by commas. */
static Vector<DeclaredPass> passes_of(const bNode &node)
{
  Vector<DeclaredPass> passes;
  const std::string text = string_property(node, "usdnodes_passes");
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find(',', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    const std::string item = text.substr(start, end - start);
    start = end + 1;
    const size_t first = item.find(':');
    const size_t second = first == std::string::npos ? std::string::npos : item.find(':', first + 1);
    if (first == std::string::npos || first == 0) {
      continue;
    }
    DeclaredPass pass;
    pass.name = item.substr(0, first);
    pass.channels = std::atoi(item.substr(first + 1, second - first - 1).c_str());
    pass.kind = second == std::string::npos ? "COLOR" : item.substr(second + 1);
    passes.append(pass);
  }
  return passes;
}

static void node_declare(NodeDeclarationBuilder &b)
{
  const bNode *node = b.node_or_null();
  Vector<DeclaredPass> passes = node ? passes_of(*node) : Vector<DeclaredPass>();
  if (passes.is_empty()) {
    passes.append({RE_PASSNAME_COMBINED, 4, "COLOR"});
  }
  for (const DeclaredPass &pass : passes) {
    if (pass.name == RE_PASSNAME_COMBINED) {
      b.add_output<decl::Color>("Image"_ustr).structure_type(StructureType::Dynamic);
      b.add_output<decl::Float>("Alpha"_ustr).structure_type(StructureType::Dynamic);
    }
    else if (pass.channels == 1) {
      b.add_output<decl::Float>(UString(pass.name)).structure_type(StructureType::Dynamic);
    }
    else if (pass.kind == "VECTOR") {
      b.add_output<decl::Vector>(UString(pass.name))
          .dimensions(std::clamp(pass.channels, 2, 4))
          .structure_type(StructureType::Dynamic);
    }
    else {
      b.add_output<decl::Color>(UString(pass.name)).structure_type(StructureType::Dynamic);
    }
  }
}

using namespace blender::compositor;

class USDRenderOperation : public NodeOperation {
 public:
  using NodeOperation::NodeOperation;

  void execute() override
  {
    if (Image *image = cached_image(this->node())) {
      this->execute_from_image(*image);
      return;
    }
    const Scene *scene = &this->context().get_scene();
    const std::string layer_name = string_property(this->node(), "usdnodes_view_layer");
    int view_layer = BLI_findstringindex(
        &scene->view_layers, layer_name.c_str(), offsetof(ViewLayer, name));
    if (view_layer < 0) {
      view_layer = 0; /* the first view layer, as an unset Render Layers node */
    }

    for (const bNodeSocket *output : this->node().output_sockets()) {
      if (!is_socket_available(output)) {
        continue;
      }
      Result &result = this->get_result(output->identifier);
      if (!result.should_compute()) {
        continue;
      }
      const bool alpha = StringRef(output->identifier) == "Alpha";
      const bool image = StringRef(output->identifier) == "Image";
      Result pass = this->context().get_pass(
          scene, view_layer, (alpha || image) ? RE_PASSNAME_COMBINED : output->identifier);
      if (alpha) {
        extract_alpha(this->context(), pass, result);
      }
      else {
        result.set_type(pass.type());
        result.set_precision(pass.precision());
        result.share_data(pass);
      }
      pass.release();
    }
  }

  /* A cached frame: the view layer's passes of a multilayer image, read as the Image node reads
   * them (the compositor's image cache). */
  void execute_from_image(Image &image)
  {
    ImageUser image_user{};
    BKE_imageuser_default(&image_user);
    /* Loading the image's buffer fills its render result (the layers of a multilayer file). */
    ImBuf *buffer = BKE_image_acquire_ibuf(&image, &image_user, nullptr);
    BKE_image_release_ibuf(&image, buffer, nullptr);
    const std::string layer_name = string_property(this->node(), "usdnodes_view_layer");
    RenderResult *render_result = BKE_image_acquire_renderresult(nullptr, &image);
    const int layer = render_result ? BLI_findstringindex(&render_result->layers,
                                                         layer_name.c_str(),
                                                         offsetof(RenderLayer, name)) :
                                      -1;
    BKE_image_release_renderresult(nullptr, &image, render_result);
    image_user.layer = std::max(layer, 0);

    for (const bNodeSocket *output : this->node().output_sockets()) {
      if (!is_socket_available(output)) {
        continue;
      }
      Result &result = this->get_result(output->identifier);
      if (!result.should_compute()) {
        continue;
      }
      const bool alpha = StringRef(output->identifier) == "Alpha";
      const bool beauty = alpha || StringRef(output->identifier) == "Image";
      const Result &cached = this->context().cache_manager().cached_images.get(
          this->context(), image, image_user, beauty ? RE_PASSNAME_COMBINED : output->identifier);
      if (!cached.is_allocated()) {
        result.allocate_invalid();
        continue;
      }
      if (alpha) {
        extract_alpha(this->context(), cached, result);
      }
      else {
        result.set_type(cached.type());
        result.set_precision(cached.precision());
        result.share_data(cached);
      }
    }
  }
};

static NodeOperation *get_compositor_operation(Context &context, const bNode &node)
{
  return new USDRenderOperation(context, node);
}

static void node_register()
{
  static bke::bNodeType ntype;

  cmp_node_type_base(&ntype, "CompositorNodeUSDRender"_ustr);
  ntype.ui_name = "USD Render";
  ntype.ui_description = "Input the passes of a USD Nodes Render node's render (its view layer, its AOVs)";
  ntype.nclass = NODE_CLASS_INPUT;
  ntype.declare = node_declare;
  ntype.get_compositor_operation = get_compositor_operation;
  ntype.default_width = bke::NodeWidth::_240;

  bke::node_register_type(ntype);
}
NOD_REGISTER_NODE(node_register)

}  // namespace blender::nodes::node_composite_usd_render_cc
