/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 *
 * The driver's own pipelines, made the first time a command needs one: a clear of part of a
 * color attachment (vkCmdClearAttachments, and a render's clear of less than the whole
 * target) is a draw of the clear color over the rectangle, as the gallium driver's scissored
 * clears are (util_blitter). The programs are NIR built here and go through the same
 * pipeline creation as an application's SPIR-V.
 */

#include "nir_builder.h"
#include "vk_shader_module.h"
#include "sgx_compiler.h"
#include "sgxv_private.h"

/* the clear program's vertex: a position, then the color (each a vec4 of floats) */
#define SGXV_CLEAR_POS_LOCATION    0u
#define SGXV_CLEAR_COLOR_LOCATION 1u

/* VS: the position as it is, the color to the pixels */
static nir_shader *
clear_vs(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, sgx_nir_options(),
                                                  "sgxv clear vs");
   nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "pos");
   nir_variable *color =
      nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "color");
   nir_variable *out_pos =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
   nir_variable *out_color =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "v_color");

   pos->data.location = VERT_ATTRIB_GENERIC0 + SGXV_CLEAR_POS_LOCATION;
   color->data.location = VERT_ATTRIB_GENERIC0 + SGXV_CLEAR_COLOR_LOCATION;
   out_pos->data.location = VARYING_SLOT_POS;
   out_color->data.location = VARYING_SLOT_VAR0;
   nir_store_var(&b, out_pos, nir_load_var(&b, pos), BITFIELD_MASK(SGXV_VEC4_COMPS));
   nir_store_var(&b, out_color, nir_load_var(&b, color), BITFIELD_MASK(SGXV_VEC4_COMPS));
   return b.shader;
}

/* FS: the color */
static nir_shader *
clear_fs(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, sgx_nir_options(),
                                                  "sgxv clear fs");
   nir_variable *color =
      nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "v_color");
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "o");

   color->data.location = VARYING_SLOT_VAR0;
   out->data.location = FRAG_RESULT_DATA0;
   nir_store_var(&b, out, nir_load_var(&b, color), BITFIELD_MASK(SGXV_VEC4_COMPS));
   return b.shader;
}

static VkResult
clear_pipeline_create(struct sgxv_device *dev)
{
   VkDevice h = sgxv_device_to_handle(dev);
   const VkPipelineLayoutCreateInfo lci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
   };
   VkResult r = dev->vk.dispatch_table.CreatePipelineLayout(h, &lci, NULL, &dev->meta.layout);

   if (r != VK_SUCCESS)
      return r;

   nir_shader *vs = clear_vs(), *fs = clear_fs();
   const VkPipelineShaderStageCreateInfo stages[] = {
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_shader_module_handle_from_nir(vs),
         .pName = "main",
      },
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_shader_module_handle_from_nir(fs),
         .pName = "main",
      },
   };
   const VkVertexInputBindingDescription bind = {
      0, SGXV_CLEAR_VERTEX_BYTES, VK_VERTEX_INPUT_RATE_VERTEX,
   };
   const VkVertexInputAttributeDescription attrs[] = {
      {SGXV_CLEAR_POS_LOCATION, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
      {SGXV_CLEAR_COLOR_LOCATION, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
       SGXV_VEC4_COMPS * sizeof(float)},
   };
   const VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &bind,
      .vertexAttributeDescriptionCount = ARRAY_SIZE(attrs),
      .pVertexAttributeDescriptions = attrs,
   };
   const VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   const VkPipelineViewportStateCreateInfo vps = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .scissorCount = 1,
   };
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE,
      .lineWidth = 1.0f,
   };
   const VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
   };
   /* (a clear writes every component, whatever a pipeline's mask) */
   const VkPipelineColorBlendAttachmentState cba = {
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
   };
   const VkPipelineColorBlendStateCreateInfo cb = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &cba,
   };
   const VkDynamicState dyns[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   const VkPipelineDynamicStateCreateInfo ds = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = ARRAY_SIZE(dyns),
      .pDynamicStates = dyns,
   };
   /* (the format names a color attachment; the draw's target is the render's) */
   const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
   const VkPipelineRenderingCreateInfo ri = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &fmt,
   };
   const VkGraphicsPipelineCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = &ri,
      .stageCount = ARRAY_SIZE(stages),
      .pStages = stages,
      .pVertexInputState = &vi,
      .pInputAssemblyState = &ia,
      .pViewportState = &vps,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cb,
      .pDynamicState = &ds,
      .layout = dev->meta.layout,
   };
   VkPipeline pipe = VK_NULL_HANDLE;

   r = sgxv_CreateGraphicsPipelines(h, VK_NULL_HANDLE, 1, &ci, NULL, &pipe);
   ralloc_free(vs);
   ralloc_free(fs);
   if (r != VK_SUCCESS)
      return r;
   dev->meta.clear = sgxv_pipeline_from_handle(pipe);
   return VK_SUCCESS;
}

struct sgxv_pipeline *
sgxv_meta_clear_pipeline(struct sgxv_device *dev)
{
   simple_mtx_lock(&dev->meta.lock);
   if (!dev->meta.clear && !dev->meta.failed && clear_pipeline_create(dev) != VK_SUCCESS)
      dev->meta.failed = true;
   simple_mtx_unlock(&dev->meta.lock);
   return dev->meta.clear;
}

void
sgxv_meta_finish(struct sgxv_device *dev)
{
   VkDevice h = sgxv_device_to_handle(dev);

   if (dev->meta.clear)
      sgxv_DestroyPipeline(h, sgxv_pipeline_to_handle(dev->meta.clear), NULL);
   if (dev->meta.layout)
      dev->vk.dispatch_table.DestroyPipelineLayout(h, dev->meta.layout, NULL);
   simple_mtx_destroy(&dev->meta.lock);
}
