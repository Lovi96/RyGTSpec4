// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/game_title.h"
#include "common/types.h"
#include "common/vr_switch.h"

namespace VideoCore {

// TITLE-001: the defaults that differ between GT Sport and GT7, in one table. Each was set for
// one game by a fix measured on that game; a merge of the two renderers that kept one side's
// value would have changed the other game without a line of conflict to show for it. A switch
// read where the default is used still overrides it. A row leaves this table when one value is
// proven on both games.
struct TitleDefaults {
    // SHADGT_BINDLESS: shaders read buffers through a table and pictures through one heap, not through descriptor sets
    // (FEAT-SGT-082). On in both games (PERF-GTS-533, PERF-GT7-318). This row and the next stay until the PGO profile is
    // recorded again: what reads them is inlined into the functions that run for every draw, and those were compiled
    // without their profile when it was taken out.
    bool bindless;
    // SHADGT_SEEN_SELECT: a draw that comes again every frame is recognised and its pipeline is not looked up anew
    // (FEAT-SGT-080). On in both games where bindless is (PERF-GTS-534: GT Sport 17.8 ms a frame to 17.1 in motion;
    // PERF-GT7-318: GT7 17.4 to 16.7, the 60 fps limit).
    bool recognise_draws;
    // SHADGT_JOINED_MAD: the PS4's multiply-add as one operation (PERF-SGT-479). GT7: on, on NVIDIA with bindless
    // (PERF-GT7-318). GT Sport: off, not tried there.
    bool joined_mad;
    // SHADGT_DRAW_TAG_SEND: draws carry the engine's identity of them, by which one that comes again is known
    // (FEAT-SGT-079). GT7: on where its draw calls are the known ones (PERF-GT7-318). GT Sport has no such place, and a
    // draw is known by what it draws (PERF-GTS-534).
    bool draw_markers;
    // SHADGT_ASYNC_COMPUTE, SHADGT_VR_PARTICLE_QUEUE: work of the game's compute queues runs on the card's compute queues,
    // beside the drawing (PERF-SGT-496, PERF-GT7-321). GT7: on, on NVIDIA with bindless (PERF-GT7-329). GT Sport: off, they
    // know GT7's programs only.
    bool compute_queues;
    // SHADGT_NATIVE_PREPARE: game job threads prepare the draws for the recorder. GT Sport:
    // on with the native renderer (PERF-316) where bindless is off. GT7: off (FIX-229).
    bool prepared_draws;
    // FIX-229 (GT7): prepared draws are refused while the hull-shader LDS emulation is on
    // (FIX-227, on by default) unless SHADGT_NATIVE_PREPARE_FORCE=1: with eight prepare workers
    // two of three Alsace runs lost the GPU device.
    bool prepared_draws_refused_with_lds;
    // SHADGT_NATIVE_CHUNK_MB: the recorder's upload chunk. GT Sport: 64 MB (PERF-GTS-407).
    // GT7: 1 MB (FIX-GT7-047: about 350 lists wait while a race loads, each holding a chunk).
    u32 native_chunk_mb;
    // SHADGT_DRIVER_CACHE_MAX_MB: the driver cache file's size limit. GT Sport: 4096
    // (PERF-GTS-407). GT7: 2048 (FIX-GT7-049: the driver keeps the whole file in memory).
    u32 driver_cache_max_mb;
    // FIX-SGT-010 (SHADGT_DRIVER_CACHE_ROTATE_MB): a driver cache file over this size is moved to
    // .old at start and the driver starts an empty one. The driver never drops pipelines, so
    // every renderer build that changes shader code adds a set the next builds never use, and
    // the driver keeps the whole file in memory: GT7's had grown to 2.96 GB (15.0 GiB resident
    // after 16 minutes; 11.8 GiB with a fresh cache, which was 229 MB after that session).
    // GT Sport: 2048. GT7: 1024.
    u32 driver_cache_rotate_mb;
    // GT7: the driver cache file also follows the pipeline cache setting.
    bool driver_cache_follows_pipeline_cache;
    // SHADGT_NATIVE_KEEP_TEXTURES_MB unset: idle textures kept up to an eighth of the device
    // budget (GT Sport, VRAM-KEEP-001) or half the video memory setting (GT7, FIX-GT7-030).
    bool kept_textures_from_vram_setting;
    // SHADGT_SO_SKIP unset, on NVIDIA: blended draws on shader objects (GT Sport, FIX-GTS-449)
    // or kept off them (GT7, SO-017). Other vendors keep them off for both games.
    bool so_blend_on_nvidia;
};

constexpr TitleDefaults TitleDefaultsOf(Common::GameTitle title) {
    switch (title) {
    case Common::GameTitle::Gt7:
        return {
            .bindless = true,
            .recognise_draws = true,
            .joined_mad = true,
            .draw_markers = true,
            .compute_queues = true,
            .prepared_draws = false,
            .prepared_draws_refused_with_lds = true,
            .native_chunk_mb = 1,
            .driver_cache_max_mb = 2048,
            .driver_cache_rotate_mb = 1024,
            .driver_cache_follows_pipeline_cache = true,
            .kept_textures_from_vram_setting = true,
            .so_blend_on_nvidia = false,
        };
    case Common::GameTitle::GtSport:
    default:
        return {
            .bindless = true,
            .recognise_draws = true,
            .joined_mad = false,
            .draw_markers = false,
            .compute_queues = false,
            .prepared_draws = true,
            .prepared_draws_refused_with_lds = false,
            .native_chunk_mb = 64,
            .driver_cache_max_mb = 4096,
            .driver_cache_rotate_mb = 2048,
            .driver_cache_follows_pipeline_cache = false,
            .kept_textures_from_vram_setting = false,
            .so_blend_on_nvidia = true,
        };
    }
}

inline const TitleDefaults& CurrentTitleDefaults() {
    static const TitleDefaults defaults = [] {
        TitleDefaults now = TitleDefaultsOf(Common::CurrentGameTitle());
        if (Common::VrAsked()) { // FEAT-GT7-300: a race in a headset has its own ways (vr_switch.h)
            now.bindless = now.recognise_draws = now.joined_mad = now.draw_markers = now.compute_queues = false;
        }
        return now;
    }();
    return defaults;
}

} // namespace VideoCore
