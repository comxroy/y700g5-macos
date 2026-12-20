#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build real NativeAdrenoMetal.bundle (Metal -> metal2vulkan -> Mesa Turnip A840v2) for macOS 27.3.

Orchestrates the upstream UniXNU Turnip + metal2vulkan + AdrenoMetal macOS 27.3 pipeline
with the SM8850P Adreno 840v2 Turnip patch (chip_id 0x44050a31 / 0x44050a01 -> gpu_id 840
and AArch64 `dsb sy` write-combined BO command-stream barriers).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK_UX = ROOT / ".work/UniXNU"
A840_PATCH_REL = "patches/mesa/baldur-turnip-a840.patch"


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def ensure_mesa_venv(ux: Path) -> None:
    venv = ux / ".cache/mesa-venv"
    meson_bin = venv / "bin/meson"
    if meson_bin.is_file():
        return
    run([sys.executable, "-m", "venv", str(venv)])
    req = ux / "scripts/requirements-adreno-compiler.txt"
    run([str(venv / "bin/pip"), "install", "--quiet", "--upgrade", "pip"])
    run([str(venv / "bin/pip"), "install", "--quiet", "-r", str(req)])


def apply_a840_turnip_hunks(mesa: Path) -> None:
    """Apply SM8850P Adreno 840v2 gpu_id, device-window, WC barriers, Gen8 tex/UBWC & sysmem flush hunks."""
    knl = mesa / "src/freedreno/vulkan/tu_knl_darwin.cc"
    knl_text = knl.read_text()

    chip_anchor = "   if (info->chip_id == 0x43050a01)\n      device->dev_id.gpu_id = 740;\n"
    chip_add = (
        chip_anchor
        + "   if (info->chip_id == 0x44050a31 || info->chip_id == 0x44050a01)\n"
        + "      device->dev_id.gpu_id = 840;\n"
    )
    if chip_anchor not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing chip_id 0x43050a01 anchor")
    if "0x44050a31" not in knl_text:
        knl_text = knl_text.replace(chip_anchor, chip_add, 1)

    coh_anchor = (
        "   device->has_cached_coherent_memory = !!(dw.params.flags & NativeAdrenoParamsOwnedCoherent);\n"
    )
    coh_replace = (
        "   device->has_cached_coherent_memory =\n"
        "      !!(dw.params.flags & NativeAdrenoParamsOwnedCoherent) || info->chip_id == 0x44050a31 || info->chip_id == 0x44050a01;\n"
    )
    if coh_anchor not in knl_text and coh_replace not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing has_cached_coherent_memory anchor")
    if coh_anchor in knl_text:
        knl_text = knl_text.replace(coh_anchor, coh_replace, 1)

    # When a process's device connection lands in a different kernel slot than its enumeration
    # probe (e.g. concurrent clients), adopt this connection's own GPU VA window before seeding
    # the VMA heap so BoMap never fails.
    dev_win_anchor = (
        "   if (!dw.open) {\n"
        "      VkResult result = dw_open_connection(dev->physical_device->instance);\n"
        "      if (result != VK_SUCCESS)\n"
        "         return result;\n"
        "   }\n"
    )
    dev_win_add = (
        dev_win_anchor
        + "   if (dw.info.va_size &&\n"
        + "       (dw.info.va_start != dev->physical_device->va_start ||\n"
        + "        dw.info.va_size != dev->physical_device->va_size)) {\n"
        + "      dev->physical_device->va_start = dw.info.va_start;\n"
        + "      dev->physical_device->va_size = dw.info.va_size;\n"
        + "   }\n"
    )
    if dev_win_anchor not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing darwin_device_init anchor")
    if "dev->physical_device->va_start = dw.info.va_start;" not in knl_text:
        knl_text = knl_text.replace(dev_win_anchor, dev_win_add, 1)

    submit_anchor = (
        "      const uint64_t began = tu_trace_clock_ns();\n"
        "      kern_return_t kr = use_manifest\n"
    )
    submit_add = (
        "      const uint64_t began = tu_trace_clock_ns();\n"
        "#if defined(__aarch64__)\n"
        '      __asm__ volatile("dsb sy" ::: "memory");\n'
        "#endif\n"
        "      kern_return_t kr = use_manifest\n"
    )
    if submit_anchor not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing darwin_submit_chunk anchor")
    if '__asm__ volatile("dsb sy"' not in knl_text:
        knl_text = knl_text.replace(submit_anchor, submit_add, 1)
    knl.write_text(knl_text)

    # A8XX TEX_LINE_OFFSET is in bits, not bytes.
    desc_h = mesa / "src/freedreno/vulkan/tu_descriptor_set.h"
    desc_text = desc_h.read_text()
    tlo_anchor = "      desc[6] = pkt_field_set(A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET, desc[6], tex_line_offset);\n"
    tlo_replace = "      desc[6] = pkt_field_set(A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET, desc[6], tex_line_offset * 8);\n"
    if tlo_anchor not in desc_text and tlo_replace not in desc_text:
        raise SystemExit("tu_descriptor_set.h: missing A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET anchor")
    if tlo_anchor in desc_text:
        desc_text = desc_text.replace(tlo_anchor, tlo_replace, 1)
        desc_h.write_text(desc_text)

    # Clean CCU + invalidate UCHE before sysmem draws that read input attachments
    # (Metal framebuffer fetch: Core Animation glass/backdrop/vibrancy and RenderBox clips/shadows).
    util_h = mesa / "src/freedreno/vulkan/tu_util.h"
    util_h_text = util_h.read_text()
    uh_anchor = "   TU_DEBUG_COMPUTE_ROUND_ROBIN      = BITFIELD64_BIT(37),\n"
    uh_add = (
        uh_anchor
        + "   TU_DEBUG_NO_FB_FLUSH              = BITFIELD64_BIT(38),\n"
        + "   TU_DEBUG_FB_FLUSH_ALL             = BITFIELD64_BIT(39),\n"
    )
    if uh_anchor not in util_h_text:
        raise SystemExit("tu_util.h: missing TU_DEBUG_COMPUTE_ROUND_ROBIN anchor")
    if "TU_DEBUG_NO_FB_FLUSH" not in util_h_text:
        util_h.write_text(util_h_text.replace(uh_anchor, uh_add, 1))

    util_cc = mesa / "src/freedreno/vulkan/tu_util.cc"
    util_cc_text = util_cc.read_text()
    uc_anchor = '   { "computeroundrobin", TU_DEBUG_COMPUTE_ROUND_ROBIN },\n'
    uc_add = (
        uc_anchor
        + '   { "nofbflush", TU_DEBUG_NO_FB_FLUSH },\n'
        + '   { "fbflushall", TU_DEBUG_FB_FLUSH_ALL },\n'
    )
    if uc_anchor not in util_cc_text:
        raise SystemExit("tu_util.cc: missing computeroundrobin anchor")
    if "TU_DEBUG_NO_FB_FLUSH" not in util_cc_text:
        util_cc.write_text(util_cc_text.replace(uc_anchor, uc_add, 1))

    cmd_buf = mesa / "src/freedreno/vulkan/tu_cmd_buffer.cc"
    cmd_text = cmd_buf.read_text()
    end_anchor = (
        "   tu_cs_end(&cmd_buffer->cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_epilogue_cs);\n\n"
        "   return vk_command_buffer_end(&cmd_buffer->vk);\n"
    )
    end_add = (
        "   tu_cs_end(&cmd_buffer->cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_epilogue_cs);\n\n"
        "#if defined(__aarch64__)\n"
        '   __asm__ volatile("dsb sy" ::: "memory");\n'
        "#endif\n"
        "   return vk_command_buffer_end(&cmd_buffer->vk);\n"
    )
    if end_anchor not in cmd_text:
        raise SystemExit("tu_cmd_buffer.cc: missing tu_EndCommandBuffer anchor")
    if '__asm__ volatile("dsb sy"' not in cmd_text:
        cmd_text = cmd_text.replace(end_anchor, end_add, 1)

    fb_helper_anchor = (
        "   if (!cmd->state.blit_cache_cleaned) {\n"
        "      cmd->state.renderpass_cache.flush_bits |=\n"
        "         TU_CMD_FLAG_CACHE_INVALIDATE | TU_CMD_FLAG_BLIT_CACHE_CLEAN |\n"
        "         TU_CMD_FLAG_WAIT_FOR_IDLE;\n"
        "   }\n"
        "}\n"
    )
    fb_helper_add = (
        fb_helper_anchor
        + "\nstatic bool\n"
        + "tu_draw_reads_own_attachments(const struct tu_cmd_buffer *cmd)\n"
        + "{\n"
        + "   const struct tu_shader *fs = cmd->state.shaders[MESA_SHADER_FRAGMENT];\n"
        + "   if (fs && fs->fs.dynamic_input_attachments_used)\n"
        + "      return true;\n"
        + "   if (fs && fs->variant && fs->variant->num_samp > 0 && cmd->state.subpass && cmd->state.subpass->input_count)\n"
        + "      return true;\n"
        + "   if (!TU_DEBUG(FB_FLUSH_ALL))\n"
        + "      return false;\n"
        + "   if (cmd->state.subpass && (cmd->state.subpass->feedback_loop_color || cmd->state.subpass->feedback_loop_ds))\n"
        + "      return true;\n"
        + "   return false;\n"
        + "}\n\n"
        + "template <chip CHIP>\n"
        + "static void\n"
        + "tu_sysmem_feedback_flush(struct tu_cmd_buffer *cmd, struct tu_cs *cs)\n"
        + "{\n"
        + "   tu_cond_exec_start(cs, CP_COND_REG_EXEC_0_MODE(RENDER_MODE) | CP_COND_REG_EXEC_0_SYSMEM);\n"
        + "   tu_emit_event_write<CHIP>(cmd, cs, FD_CCU_CLEAN_COLOR);\n"
        + "   tu_emit_event_write<CHIP>(cmd, cs, FD_CCU_CLEAN_DEPTH);\n"
        + "   tu_emit_event_write<CHIP>(cmd, cs, FD_CACHE_INVALIDATE);\n"
        + "   if (CHIP >= A7XX)\n"
        + "      tu_emit_event_write<CHIP>(cmd, cs, FD_CCU_CLEAN_BLIT_CACHE);\n"
        + "   tu_cs_emit_pkt7(cs, CP_WAIT_MEM_WRITES, 0);\n"
        + "   tu_cs_emit_wfi(cs);\n"
        + "   tu_cs_emit_pkt7(cs, CP_WAIT_FOR_ME, 0);\n"
        + "   tu_cond_exec_end(cs);\n"
        + "}\n"
    )
    if fb_helper_anchor not in cmd_text:
        raise SystemExit("tu_cmd_buffer.cc: missing tu_flush_dynamic_input_attachments anchor")
    if "tu_sysmem_feedback_flush" not in cmd_text:
        cmd_text = cmd_text.replace(fb_helper_anchor, fb_helper_add, 1)

    fb_call_anchor = (
        "   if (cmd->state.dirty & TU_CMD_DIRTY_FS)\n"
        "      tu_flush_dynamic_input_attachments(cmd);\n\n"
        "   tu_emit_cache_flush_renderpass<CHIP>(cmd);\n"
    )
    fb_call_add = (
        fb_call_anchor
        + "\n   if (!TU_DEBUG(NO_FB_FLUSH) && tu_draw_reads_own_attachments(cmd))\n"
        + "      tu_sysmem_feedback_flush<CHIP>(cmd, cs);\n"
    )
    if fb_call_anchor not in cmd_text:
        raise SystemExit("tu_cmd_buffer.cc: missing tu6_draw_common flush anchor")
    if "tu_sysmem_feedback_flush<CHIP>" not in cmd_text:
        cmd_text = cmd_text.replace(fb_call_anchor, fb_call_add, 1)
    cmd_buf.write_text(cmd_text)

    # Gen8 multi-plane UBWC base addresses.
    fd6 = mesa / "src/freedreno/fdl/fd6_view.cc"
    fd6_text = fd6.read_text()
    fd6_a1 = (
        "   view->offset = fdl_surface_offset(layout, args->base_miplevel, args->base_array_layer);\n"
        "   uint64_t base_addr = args->iova + view->offset;\n"
        "   uint64_t ubwc_addr = args->iova +\n"
        "      fdl_ubwc_offset(layout, args->base_miplevel, args->base_array_layer);\n"
    )
    fd6_r1 = (
        "   view->offset = fdl_surface_offset(layout, args->base_miplevel, args->base_array_layer);\n"
        "   bool multi_plane = args->format == PIPE_FORMAT_R8_G8B8_420_UNORM ||\n"
        "                      args->format == PIPE_FORMAT_G8_B8R8_420_UNORM ||\n"
        "                      args->format == PIPE_FORMAT_G8_B8_R8_420_UNORM;\n"
        "   bool ubwc_enabled = fdl_ubwc_enabled(layout, args->base_miplevel);\n"
        "   uint64_t base_addr[3] = {0};\n"
        "   const unsigned plane_count = util_format_get_num_planes(args->format);\n"
        "   if (multi_plane) {\n"
        "      if (ubwc_enabled) {\n"
        "         for (uint32_t i = 0; i < plane_count; i++) {\n"
        "            base_addr[i] = args->iova +\n"
        "               fdl_ubwc_offset(layouts[i], args->base_miplevel, args->base_array_layer);\n"
        "         }\n"
        "      } else {\n"
        "         for (uint32_t i = 0; i < plane_count; i++) {\n"
        "            base_addr[i] = args->iova +\n"
        "               fdl_surface_offset(layouts[i], args->base_miplevel, args->base_array_layer);\n"
        "         }\n"
        "      }\n"
        "   } else {\n"
        "      base_addr[0] = args->iova + view->offset;\n"
        "      base_addr[1] = args->iova +\n"
        "         fdl_ubwc_offset(layout, args->base_miplevel, args->base_array_layer);\n"
        "   }\n"
    )
    if "bool multi_plane =" not in fd6_text:
        for old, new in (
            (fd6_a1, fd6_r1),
            (
                "   enum a6xx_tile_mode tile_mode = (enum a6xx_tile_mode)fdl_tile_mode(layout, args->base_miplevel);\n\n"
                "   bool ubwc_enabled = fdl_ubwc_enabled(layout, args->base_miplevel);\n",
                "   enum a6xx_tile_mode tile_mode = (enum a6xx_tile_mode)fdl_tile_mode(layout, args->base_miplevel);\n",
            ),
            (
                "      view->descriptor[4] = base_addr;\n"
                "      view->descriptor[5] = (base_addr >> 32) | A6XX_TEX_MEMOBJ_5_DEPTH(depth);\n",
                "      view->descriptor[4] = base_addr[0];\n"
                "      view->descriptor[5] = (base_addr[0] >> 32) | A6XX_TEX_MEMOBJ_5_DEPTH(depth);\n",
            ),
            (
                "      if (args->format == PIPE_FORMAT_R8_G8B8_420_UNORM ||\n"
                "          args->format == PIPE_FORMAT_G8_B8R8_420_UNORM ||\n"
                "          args->format == PIPE_FORMAT_G8_B8_R8_420_UNORM) {\n"
                "         /* chroma offset re-uses MIPLVLS bits */\n"
                "         assert(args->level_count == 1);\n"
                "         if (args->chroma_offsets[0] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[0] |= A6XX_TEX_MEMOBJ_0_CHROMA_MIDPOINT_X;\n"
                "         if (args->chroma_offsets[1] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[0] |= A6XX_TEX_MEMOBJ_0_CHROMA_MIDPOINT_Y;\n\n"
                "         uint64_t base_addr[3];\n\n"
                "         if (ubwc_enabled) {\n"
                "            view->descriptor[3] |= A6XX_TEX_MEMOBJ_3_FLAG;\n"
                "            /* no separate ubwc base, image must have the expected layout */\n"
                "            for (uint32_t i = 0; i < 3; i++) {\n"
                "               base_addr[i] = args->iova +\n"
                "                  fdl_ubwc_offset(layouts[i], args->base_miplevel, args->base_array_layer);\n"
                "            }\n"
                "         } else {\n"
                "            for (uint32_t i = 0; i < 3; i++) {\n"
                "               base_addr[i] = args->iova +\n"
                "                  fdl_surface_offset(layouts[i], args->base_miplevel, args->base_array_layer);\n"
                "            }\n"
                "         }\n\n"
                "         view->descriptor[4] = base_addr[0];\n"
                "         view->descriptor[5] |= base_addr[0] >> 32;\n",
                "      if (multi_plane) {\n"
                "         /* chroma offset re-uses MIPLVLS bits */\n"
                "         assert(args->level_count == 1);\n"
                "         if (args->chroma_offsets[0] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[0] |= A6XX_TEX_MEMOBJ_0_CHROMA_MIDPOINT_X;\n"
                "         if (args->chroma_offsets[1] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[0] |= A6XX_TEX_MEMOBJ_0_CHROMA_MIDPOINT_Y;\n\n"
                "         if (ubwc_enabled) {\n"
                "            view->descriptor[3] |= A6XX_TEX_MEMOBJ_3_FLAG;\n"
                "         }\n\n",
            ),
            (
                "         view->descriptor[7] = ubwc_addr;\n"
                "         view->descriptor[8] = ubwc_addr >> 32;\n",
                "         view->descriptor[7] = base_addr[1];\n"
                "         view->descriptor[8] = base_addr[1] >> 32;\n",
            ),
            (
                "      descriptor[0] = A8XX_TEX_MEMOBJ_0_BASE_LO(base_addr);\n"
                "      descriptor[1] = A8XX_TEX_MEMOBJ_1_BASE_HI(base_addr >> 32) |\n"
                "                      A8XX_TEX_MEMOBJ_1_TYPE(fdl6_tex_type(args->type, false)) |\n"
                "                      A8XX_TEX_MEMOBJ_1_DEPTH(depth);\n",
                "      descriptor[0] = A8XX_TEX_MEMOBJ_0_BASE_LO(base_addr[0]);\n"
                "      descriptor[1] = A8XX_TEX_MEMOBJ_1_BASE_HI(base_addr[0] >> 32) |\n"
                "                      A8XX_TEX_MEMOBJ_1_TYPE(fdl6_tex_type(args->type, false));\n",
            ),
            (
                "      descriptor[6] = A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET(pitch * 8) |   /* in bits */\n"
                "                      A8XX_TEX_MEMOBJ_6_MIN_LINE_OFFSET(layout->pitchalign - 6) |\n"
                "                      A8XX_TEX_MEMOBJ_6_MIPLVLS(args->level_count - 1);\n\n"
                "      if (args->format == PIPE_FORMAT_R8_G8B8_420_UNORM ||\n"
                "          args->format == PIPE_FORMAT_G8_B8R8_420_UNORM ||\n"
                "          args->format == PIPE_FORMAT_G8_B8_R8_420_UNORM) {\n"
                "         uint64_t base_addr[3];\n\n"
                "         if (ubwc_enabled) {\n"
                "            descriptor[4] |= A8XX_TEX_MEMOBJ_4_FLAG;\n"
                "            /* no separate ubwc base, image must have the expected layout */\n"
                "            for (uint32_t i = 0; i < 3; i++) {\n"
                "               base_addr[i] = args->iova +\n"
                "                  fdl_ubwc_offset(layouts[i], args->base_miplevel, args->base_array_layer);\n"
                "            }\n"
                "         } else {\n"
                "            for (uint32_t i = 0; i < 3; i++) {\n"
                "               base_addr[i] = args->iova +\n"
                "                  fdl_surface_offset(layouts[i], args->base_miplevel, args->base_array_layer);\n"
                "            }\n"
                "         }\n\n"
                "         descriptor[4] |= A8XX_TEX_MEMOBJ_4_BASE_U_LO(base_addr[1]);\n"
                "         descriptor[5] |= A8XX_TEX_MEMOBJ_5_BASE_U_HI(base_addr[1] >> 32);\n\n"
                "         if (args->chroma_offsets[0] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[7] |= A8XX_TEX_MEMOBJ_7_UV_OFFSET_H(0.25);\n"
                "         if (args->chroma_offsets[1] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[7] |= A8XX_TEX_MEMOBJ_7_UV_OFFSET_V(0.25);\n\n"
                "         descriptor[8] |= A8XX_TEX_MEMOBJ_8_BASE_V_LO(base_addr[2]);\n"
                "         descriptor[9] |= A8XX_TEX_MEMOBJ_9_BASE_V_HI(base_addr[2] >> 32) |\n"
                "                          A8XX_TEX_MEMOBJ_9_UV_PITCH(fdl_pitch(layouts[1], args->base_miplevel));\n\n"
                "         return;\n"
                "      } else if (args->filter_width) {\n"
                "         descriptor[5] |= A8XX_TEX_MEMOBJ_5_FILTER_SIZE_X(args->filter_width) |\n"
                "                          A8XX_TEX_MEMOBJ_5_FILTER_SIZE_Y(args->filter_height) |\n"
                "                          A8XX_TEX_MEMOBJ_5_FILTER_OFFSET_X(args->filter_center_x) |\n"
                "                          A8XX_TEX_MEMOBJ_5_FILTER_OFFSET_Y(args->filter_center_y);\n"
                "      }\n",
                "      descriptor[6] = A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET(pitch * 8) |   /* in bits */\n"
                "                      A8XX_TEX_MEMOBJ_6_MIPLVLS(args->level_count - 1);\n\n"
                "      if (multi_plane) {\n"
                "         if (ubwc_enabled) {\n"
                "            descriptor[4] |= A8XX_TEX_MEMOBJ_4_FLAG;\n"
                "         }\n\n"
                "         descriptor[4] |= A8XX_TEX_MEMOBJ_4_BASE_U_LO(base_addr[1]);\n"
                "         descriptor[5] |= A8XX_TEX_MEMOBJ_5_BASE_U_HI(base_addr[1] >> 32);\n\n"
                "         if (args->chroma_offsets[0] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[7] |= A8XX_TEX_MEMOBJ_7_UV_OFFSET_H(0.25);\n"
                "         if (args->chroma_offsets[1] == FDL_CHROMA_LOCATION_MIDPOINT)\n"
                "            view->descriptor[7] |= A8XX_TEX_MEMOBJ_7_UV_OFFSET_V(0.25);\n\n"
                "         descriptor[8] = A8XX_TEX_MEMOBJ_8_BASE_V_LO(base_addr[2]);\n"
                "         descriptor[9] = A8XX_TEX_MEMOBJ_9_BASE_V_HI(base_addr[2] >> 32) |\n"
                "                         A8XX_TEX_MEMOBJ_9_UV_PITCH(fdl_pitch(layouts[1], args->base_miplevel));\n\n"
                "         return;\n"
                "      } else {\n"
                "         descriptor[1] |= A8XX_TEX_MEMOBJ_1_DEPTH(depth);\n"
                "         descriptor[6] |= A8XX_TEX_MEMOBJ_6_MIN_LINE_OFFSET(layout->pitchalign - 6);\n"
                "         if (args->filter_width) {\n"
                "            descriptor[5] |= A8XX_TEX_MEMOBJ_5_FILTER_SIZE_X(args->filter_width) |\n"
                "                             A8XX_TEX_MEMOBJ_5_FILTER_SIZE_Y(args->filter_height) |\n"
                "                             A8XX_TEX_MEMOBJ_5_FILTER_OFFSET_X(args->filter_center_x) |\n"
                "                             A8XX_TEX_MEMOBJ_5_FILTER_OFFSET_Y(args->filter_center_y);\n"
                "         }\n"
                "      }\n",
            ),
            (
                "         descriptor[4] |= A8XX_TEX_MEMOBJ_4_FLAG |\n"
                "                          A8XX_TEX_MEMOBJ_4_FLAG_LO(ubwc_addr);\n"
                "         descriptor[5] |= A8XX_TEX_MEMOBJ_5_FLAG_HI(ubwc_addr >> 32) |\n",
                "         descriptor[4] |= A8XX_TEX_MEMOBJ_4_FLAG |\n"
                "                          A8XX_TEX_MEMOBJ_4_FLAG_LO(base_addr[1]);\n"
                "         descriptor[5] |= A8XX_TEX_MEMOBJ_5_FLAG_HI(base_addr[1] >> 32) |\n",
            ),
            (
                "   view->base_addr = base_addr;\n"
                "   view->ubwc_addr = ubwc_addr;\n",
                "   view->base_addr = base_addr[0];\n"
                "   view->ubwc_addr = base_addr[1];\n",
            ),
            (
                "      view->storage_descriptor[4] = base_addr;\n"
                "      view->storage_descriptor[5] = (base_addr >> 32) | A6XX_TEX_MEMOBJ_5_DEPTH(storage_depth);\n",
                "      view->storage_descriptor[4] = base_addr[0];\n"
                "      view->storage_descriptor[5] = (base_addr[0] >> 32) | A6XX_TEX_MEMOBJ_5_DEPTH(storage_depth);\n",
            ),
            (
                "      descriptor[1] = A8XX_TEX_MEMOBJ_1_BASE_HI(base_addr >> 32) |\n",
                "      descriptor[1] = A8XX_TEX_MEMOBJ_1_BASE_HI(base_addr[0] >> 32) |\n",
            ),
        ):
            if old not in fd6_text:
                raise SystemExit(f"fd6_view.cc: missing anchor: {old.splitlines()[0]}")
            fd6_text = fd6_text.replace(old, new, 1)
        fd6.write_text(fd6_text)


def ensure_mesa_source(ux: Path) -> None:
    pins_path = ux / "scripts/data/adreno-compiler-inputs.json"
    pins = json.loads(pins_path.read_text())
    mesa_cfg = pins["mesa"]
    commit = mesa_cfg["commit"]
    mesa_dir = ux / ".cache/mesa-work"
    a840_patch = ux / A840_PATCH_REL

    # If restored from cache at the exact commit AND exact build-baldur-adreno-metal.py hash, keep mtimes for ninja.
    script_sha = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    stamp_file = ux / ".cache/baldur-a840-mesa.sha256"
    if (
        (mesa_dir / ".git").exists()
        and a840_patch.is_file()
        and stamp_file.is_file()
        and stamp_file.read_text().strip() == script_sha
    ):
        head = subprocess.check_output(["git", "-C", str(mesa_dir), "rev-parse", "HEAD"], text=True).strip()
        if head == commit:
            if A840_PATCH_REL not in pins["patches"]:
                pins["patches"] = [*[p for p in pins["patches"] if p != A840_PATCH_REL], A840_PATCH_REL]
                pins_path.write_text(json.dumps(pins, indent=2) + "\n")
            sys.path.insert(0, str(ux / "scripts"))
            from mesa_patch_identity import validate_recorded_patches  # type: ignore

            try:
                validate_recorded_patches(ux, mesa_dir, pins)
                print(f"Mesa Turnip A840 source cache valid at {mesa_dir} ({len(pins['patches'])} recorded patches)")
                return
            except SystemExit:
                pass

    # Check if already checked out at exact commit; otherwise clone sparse
    if (mesa_dir / ".git").exists():
        head = subprocess.check_output(["git", "-C", str(mesa_dir), "rev-parse", "HEAD"], text=True).strip()
        if head != commit:
            shutil.rmtree(mesa_dir)

    if not (mesa_dir / ".git").exists():
        mesa_dir.parent.mkdir(parents=True, exist_ok=True)
        url = mesa_cfg.get("mirror") or mesa_cfg["repository"]
        try:
            run(["git", "clone", "--filter=blob:none", "--no-checkout", url, str(mesa_dir)])
            run(["git", "-C", str(mesa_dir), "fetch", "--depth", "1", "origin", commit])
        except subprocess.CalledProcessError:
            shutil.rmtree(mesa_dir, ignore_errors=True)
            run(["git", "clone", "--filter=blob:none", "--no-checkout", mesa_cfg["repository"], str(mesa_dir)])
            run(["git", "-C", str(mesa_dir), "fetch", "--depth", "1", "origin", commit])
        run(["git", "-C", str(mesa_dir), "sparse-checkout", "set", "--cone", *mesa_cfg["sparse_directories"]])
        run(["git", "-C", str(mesa_dir), "checkout", "--detach", commit])

    # Reset working tree to clean HEAD before applying upstream + A840 patches deterministically
    run(["git", "-C", str(mesa_dir), "checkout", "--force", "HEAD"])
    run(["git", "-C", str(mesa_dir), "clean", "-fd"])

    upstream_patches = [p for p in pins["patches"] if p != A840_PATCH_REL]
    for patch in upstream_patches:
        run(["git", "-C", str(mesa_dir), "apply", str(ux / patch)])

    # Snapshot pre-A840 files, apply A840 hunks, and record exact reverse-applicable diff
    touched = (
        "src/freedreno/vulkan/tu_knl_darwin.cc",
        "src/freedreno/vulkan/tu_cmd_buffer.cc",
        "src/freedreno/vulkan/tu_descriptor_set.h",
        "src/freedreno/vulkan/tu_util.h",
        "src/freedreno/vulkan/tu_util.cc",
        "src/freedreno/fdl/fd6_view.cc",
    )
    pre_files = {rel: (mesa_dir / rel).read_bytes() for rel in touched}
    apply_a840_turnip_hunks(mesa_dir)

    # Generate exact unified diff between post-upstream and post-A840 states so validate_recorded_patches passes.
    with tempfile.TemporaryDirectory(prefix="baldur-mesa-diff-", dir=ux / ".cache") as tmp_s:
        tmp = Path(tmp_s)
        run(["git", "init", "-q", str(tmp)])
        for rel, old_bytes in pre_files.items():
            p = tmp / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(old_bytes)
        run(["git", "-C", str(tmp), "add", "-A"])
        run([
            "git", "-C", str(tmp),
            "-c", "user.name=baldur", "-c", "user.email=baldur@localhost",
            "commit", "-q", "-m", "base",
        ])
        for rel in touched:
            (tmp / rel).write_bytes((mesa_dir / rel).read_bytes())
        diff_text = subprocess.check_output(["git", "-C", str(tmp), "diff", "HEAD"], text=True)
        if not diff_text.strip():
            raise SystemExit("Generated A840 Turnip diff was unexpectedly empty")
        a840_patch.parent.mkdir(parents=True, exist_ok=True)
        a840_patch.write_text(diff_text)

    if A840_PATCH_REL not in pins["patches"]:
        pins["patches"] = [*upstream_patches, A840_PATCH_REL]
        pins_path.write_text(json.dumps(pins, indent=2) + "\n")
    stamp_file.write_text(script_sha + "\n")
    print(f"Mesa Turnip A840 source prepared at {mesa_dir} ({len(pins['patches'])} recorded patches)")


def ensure_metal2vulkan_source(ux: Path) -> Path:
    pin_info = json.loads((ux / "scripts/data/gpu-metal-vulkan-inputs.json").read_text())["translator"]
    commit = pin_info["commit"]
    repo = pin_info["repository"]
    dst = ux / ".cache/gpu-reference/metal2vulkan"
    if (dst / ".git").exists():
        head = subprocess.check_output(["git", "-C", str(dst), "rev-parse", "HEAD"], text=True).strip()
        if head == commit:
            return dst
        shutil.rmtree(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    run(["git", "clone", "--filter=blob:none", "--no-checkout", repo, str(dst)])
    run(["git", "-C", str(dst), "fetch", "--depth", "1", "origin", commit])
    run(["git", "-C", str(dst), "checkout", "--detach", commit])
    return dst


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="Output directory for NativeAdrenoMetal.bundle")
    args = parser.parse_args()

    if not (WORK_UX / "scripts/build-turnip-darwin.py").is_file():
        raise SystemExit(f"Missing UniXNU checkout at {WORK_UX}")

    ensure_mesa_venv(WORK_UX)
    ensure_mesa_source(WORK_UX)
    ensure_metal2vulkan_source(WORK_UX)

    # 1. Build Mesa Turnip Vulkan ICD for macOS 27.3 arm64e (with A840v2 gpu_id + WC dsb sy barriers)
    run([sys.executable, str(WORK_UX / "scripts/build-turnip-darwin.py"), "--target", "macos27"], cwd=WORK_UX)

    # 2. Build Rust metal2vulkan bridge + Objective-C++ NativeAdrenoMetal.bundle (4 KiB ad-hoc signed).
    # Disable LLVM's AArch64 machine outliner on arm64e-apple-darwin so tail-call `br Xn` stays
    # inside its enclosing function epilogue instead of being split into tiny `_OUTLINED_FUNCTION_*`
    # stubs that rust-pac-rewrite.py rejects fail-closed.
    plugin_env = dict(os.environ)
    existing_rf = plugin_env.get("RUSTFLAGS", "").strip()
    outliner_flag = "-C llvm-args=-enable-machine-outliner=never"
    plugin_env["RUSTFLAGS"] = f"{existing_rf} {outliner_flag}".strip() if existing_rf else outliner_flag
    run([
        sys.executable,
        str(WORK_UX / "scripts/build-adreno-metal-plugin.py"),
        "--target", "macos27",
        "--no-replay",
        "--reuse-bridge",
    ], cwd=WORK_UX, env=plugin_env)

    src_bundle = WORK_UX / "build/adreno-metal-plugin-macos27/NativeAdrenoMetal.bundle"
    if not (src_bundle / "Contents/MacOS/NativeAdrenoMetal").is_file():
        raise SystemExit(f"Missing built NativeAdrenoMetal executable under {src_bundle}")
    if not (src_bundle / "Contents/MacOS/libvulkan_freedreno.dylib").is_file():
        raise SystemExit(f"Missing built libvulkan_freedreno.dylib under {src_bundle}")

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    dst_bundle = out_dir / "NativeAdrenoMetal.bundle"
    if dst_bundle.exists():
        shutil.rmtree(dst_bundle)
    shutil.copytree(src_bundle, dst_bundle)
    trust_src = WORK_UX / "build/adreno-metal-plugin-macos27/trust.json"
    if trust_src.is_file():
        shutil.copy2(trust_src, out_dir / "trust.json")
    print(f"NativeAdrenoMetal.bundle ready: {dst_bundle}")


if __name__ == "__main__":
    main()
