/* joyride's own HLE modules, registered ahead of win32hle's so they win. */
#ifndef JOYRIDE_HLE_H
#define JOYRIDE_HLE_H

#include "win32hle.h"

extern const win32hle_shim joyride_mem_guard[]; /* guarded Heap/Local/Global/VirtualAlloc aprons */
extern const win32hle_shim joyride_mss[];     /* mss32.dll (Miles) */
extern const win32hle_shim joyride_smack[];   /* smackw32.dll (Smacker), by ordinal */
extern const win32hle_shim joyride_ddraw[];   /* ddraw.dll exports win32hle lacks, Flip */
extern const win32hle_shim joyride_dplay[];   /* dplayx.dll (DirectPlay) */
extern const win32hle_shim joyride_modules[]; /* LoadLibraryA & co. for DLLs lifted with the game (modules.c) */
void joyride_lifted_dll(const char *name);    /* one of them, by its file name (before boot) */
void joyride_empty_dll(const char *name);     /* a DLL that only has to load (modules.c) */
void joyride_gta2_init(void);                 /* GTA2's own answers (gta2.c), before boot */
uint32_t joyride_gbh_export(const char *name, uint32_t lifted);   /* GTA2's renderer, function by function (gbh.c) */
float joyride_gta2_zoom_t(uint32_t cam);       /* the zoom with the screen's shape, for a camera (gbh.c) */
uint32_t joyride_gta2_zoom_height(uint32_t h, float t);   /* a camera height for it */
float joyride_gta2_drawn_t(void);                    /* the frame being drawn: that, or 1 */
int  joyride_gta2_drawn_cam(float out[3]);           /* cam_x, cam_y, cam_h (blocks) as last drawn */
void joyride_gta2_radio(int dir);                  /* the next (+1) or the previous (-1) station */
const char *joyride_gta2_radio_name(void);         /* current GTA2 radio station name (gta2.c) */
void joyride_gta2_frame_start(void);
/* GTA2's cheats: the game's own debug flags (bytes it reads from its
 * registry's Debug key at start), set by joyride while on */
int  joyride_gta2_cheat_count(void);
const char *joyride_gta2_cheat_key(int i);         /* the settings file's name */
const char *joyride_gta2_cheat_label(int i);       /* the overlay's */
extern char joyride_gta2_languages[8];             /* the gxt files the install has (main.c) */                /* as a frame starts: the radio, the settings' hold */
/* GTA2's frames between its steps (gta2_hooks.c): the frame being drawn,
 * t of the way from the step before the last to the last (-1: as the game
 * has it), the game's step it belongs to, and whether it is the game's own */
extern float joyride_gta2_lerp_t;
extern uint32_t joyride_gta2_lerp_step;
extern int joyride_gta2_lerp_real;
void joyride_gta2_cheats_apply(void);              /* each frame: the flags as set (gta2.c) */
/* GTA1 / London's live-toggleable cheats (debug.c) */
int  joyride_gta1_cheat_count(void);
const char *joyride_gta1_cheat_key(int i);
const char *joyride_gta1_cheat_label(int i);
void joyride_gta1_cheats_apply(int in_play);
int  joyride_gta1_cycle_car(int dir);              /* new model >= 0, or -1 if not in a car */
void joyride_overlay_hold_point(void);
void joyride_gta2_arrows_set(uint32_t bits);
uint32_t joyride_gta2_arrows_shown(void);           /* the arrows drawn last frame, a bit each (gta2.c) */
/* Direct3D on the GPU (d3d_sdlgpu.c): GTA2's, at the screen's resolution */
struct SDL_GPUDevice; struct SDL_GPUTexture; struct SDL_GPUCommandBuffer;
int  joyride_d3d_gpu_enable(struct SDL_GPUDevice *dev);
void joyride_d3d_output(int w, int h);            /* the size it draws to fit */
struct SDL_GPUTexture *joyride_d3d_picture(struct SDL_GPUCommandBuffer *cmd, int *w, int *h);
struct SDL_GPUDevice *joyride_screen_device(void);
void joyride_screen_pixels(int *w, int *h);

/* Which game this joyride carries: 1 GTA (and London), 2 GTA2. main.c sets
 * it from the lifted code before anything else; what reads or writes GTA1's
 * memory (the pad, saves, the map, the pause...) runs for 1 only. */
extern int joyride_game;

void joyride_dplay_shutdown(void);           /* close any network session (dplay.c) */

/* bilinear texture filtering (texfilter.c): on/off, and the env setup */
extern uint32_t joyride_texfilter;            /* 0 off, 1 CPU, 2 GPU */
void joyride_texfilter_set(int on);
/* the GPU path's recording (texfilter.c), for the presenter */
void joyride_gbuf_size(int pitch_px, int rows);
int  joyride_gbuf_frame(const uint32_t **gb, int *pitch_px, int *rows);
void joyride_gbuf_changes(void (*page)(void *ctx, int slot, const uint8_t *texels),
                          void (*pal)(void *ctx, int slot, const uint32_t *colours), void *ctx);
void joyride_gbuf_done(void);
void joyride_gbuf_stats(int *pages, int *pals, int *resets, int *mid, int *midpal);
extern int joyride_tex_gpu_pages;           /* layers of the GPU's page texture */
void joyride_gbuf_forget(void);
uint32_t joyride_tex_page_slot(uint32_t page);
uint32_t joyride_tex_pal_slot(uint32_t pal);

/* the screen size in play (display.c): setup after boot, before run, with
 * the size wanted (0 x 0: the game's own); request from the overlay; apply
 * at the frame's safe point */
void joyride_display_setup(int w, int h);
void joyride_display_request(int w, int h);
void joyride_display_apply(void);
int  joyride_display_pending(void);
void joyride_display_current(int *w, int *h);
int  joyride_display_valid(int w, int h);
extern uint32_t joyride_rows;              /* the renderer's row table (guest address) */

/* the hardware renderer (hwrender.c): the world's quads, drawn by the GPU */
#define JOYRIDE_KEY 0xA5FF00FFu            /* the surface before the CPU draws (no game colour has A5 on top) */
#define JOYRIDE_QUAD_VERTICAL     1u       /* spans run down, not across */
#define JOYRIDE_QUAD_KEYED        2u       /* colour 0 is see-through */
#define JOYRIDE_QUAD_BLEND        4u       /* 50/50 with what is below */
#define JOYRIDE_QUAD_TILE         8u       /* a 64x64 world tile: filter within it */
#define JOYRIDE_QUAD_CUTAWAY_ROOF 16u      /* elevated lid or upper-story wall: dissolves to glass inside cutaway lens */
#define JOYRIDE_QUAD_CUTAWAY_WALL 32u      /* 1st-story wall above player's floor: semi-translucent inside cutaway lens */
typedef struct {                           /* std430, as shaders/hwquad.vert reads it */
    float x[4], y[4];                      /* corners, game pixels */
    float u[4], v[4];                      /* page coordinates, texels */
    uint32_t page, pal, mode, pad;         /* texture page slot, palette slot, JOYRIDE_QUAD_* */
} joyride_quad;
extern int joyride_hwrender;
void joyride_hw_begin(void);
void joyride_hw_step_zlevel(void);         /* advances Z-level tracker per 0x43B620 pass */
int  joyride_hw_quads(const joyride_quad **q);   /* -1: not in use this frame */
void joyride_hw_done(void);
int  joyride_hw_active(void);                 /* this draw is the hardware renderer's */
void joyride_hw_mark(uint32_t surface, int band, int x0, int x1);   /* the CPU drew there (bands of 64 rows) */
void joyride_gbuf_dims(int *pitch_px, int *rows);

/* controllers (src/platform/pad.c) and the radio (mss.c) */
extern int joyride_controls_modern;
void joyride_pad_init(void);
void joyride_pad_shutdown(void);                /* silence rumble before exit */
void joyride_pad_event(const void *sdl_event);
int  joyride_pad_is_playstation(void);          /* 1: DualShock / DualSense prompts */
int  joyride_pad_connected(void);               /* 1: gamepad attached */
int  joyride_pad_north_held(void);              /* raw SDL gamepad NORTH (Triangle/Y) held state */
void joyride_pad_rumble(uint16_t lo, uint16_t hi, uint32_t ms);
void joyride_radio_step(int dir);
int  joyride_radio_current(void);
int  joyride_radio_station_count(void);
const char *joyride_radio_name(int track);
const char *joyride_radio_custom_track_title(void);
int  joyride_radio_select(int track);
void joyride_radio_poll(void);
void joyride_sfx_takedown(int star_dropped);    /* arcade cop-takedown audio cue (mss.c) */
void joyride_game_hold(int on);                 /* the game's sound, timers and clock held (the pause) */

/* the city map (src/platform/map.c) */
void joyride_pad_poll(void);
int  joyride_gta2_in_play(void);                /* GTA2 stepping lately (pad_gta2.c) */
int  joyride_gta2_prompt(void);                 /* its quit prompt is up */
uint32_t joyride_gta2_player(void);            /* the local player's object (pad_gta2.c), 0 if none */
void joyride_gta2_pad(const float ax[6], uint32_t buttons, uint32_t pressed);
void joyride_gta2_pad_release(void);
void joyride_gta2_log_frame(void);              /* JOYRIDE_GTA2_LOG's records */
void joyride_pad_state(float axes[6], uint32_t *buttons, float *share_f, float *share_b);
/* debugging (src/platform/debug.c) */
void joyride_debug_init(const char *data_dir);
void joyride_debug_step(uint32_t word);
void joyride_debug_frame(int kind, int32_t t, uint64_t slot_ns);
void joyride_debug_report(void);
void joyride_debug_give(void);
void joyride_debug_tank_fire(uint32_t car);
/* London 1961's drive-bys (src/platform/driveby.c) */
void joyride_script_nop(uint32_t ebp, uint32_t esp);
void joyride_driveby(uint32_t car);
int joyride_driveby_on(void);
/* network play's rules from the host (dplay.c): -1 not in a network game */
int joyride_net_driveby(void);
/* saving (src/platform/savegame.c) */
void joyride_savegame_init(const char *data_dir);
void joyride_savegame_menus(void);              /* a frame of the menus was shown */
void joyride_savegame_step(void);               /* each game step in play (pad.c) */
void joyride_savegame_report(FILE *f);          /* the L4 report's part (debug.c) */
int  joyride_savegame_can_save(void);           /* in play, a level of one's own (not a network game) */
int  joyride_savegame_save(char *msg, size_t n);/* 1 saved; msg says what happened */
int  joyride_savegame_mission_secs(void);      /* since the mission under way started, -1 none */
int  joyride_savegame_restart_mission(char *msg, size_t n); /* cleanly reset active .MIS mission back to contract start */
int  joyride_savegame_last_phone(int32_t *wx, int32_t *wy, int32_t *wz);
int  joyride_taxi_warp_gta1(int32_t target_wx, int32_t target_wy);
enum {
    JOYRIDE_TIMER_NONE = 0,
    JOYRIDE_TIMER_BOMB,
    JOYRIDE_TIMER_FRENZY,
    JOYRIDE_TIMER_PHONE,
    JOYRIDE_TIMER_DROPOFF,
    JOYRIDE_TIMER_MISSION,
    JOYRIDE_TIMER_DEADLINE,
    JOYRIDE_TIMER_PAGER
};
typedef struct {
    int active;             /* 1 if any mission/event timer is ticking */
    int kind;               /* JOYRIDE_TIMER_* */
    uint32_t timer_id;      /* stable ID for latching initial duration & start-alert flash */
    int secs_left;          /* whole seconds remaining (rounded up) */
    int total_secs;         /* initial duration in seconds (at current 1x/2x scale), 0 if unknown */
    int doubled;            /* 1 if this timer was doubled by timer_2x */
    int pre_ring;           /* 1 while in pre-ring approach phase (SURVIVE -> P_BRIEF_TIMED -> ANSWER/DROPOFF) */
    int has_target;         /* 1 if target_wx/wy is valid */
    int32_t target_wx, target_wy;
    int has_score;          /* 1 for Kill Frenzy live score progress */
    int32_t score_cur, score_goal;
    char why[40];           /* short title: WHY the timer started */
    char what[68];          /* concrete action: WHAT TO DO */
} joyride_timer_info_t;
int  joyride_savegame_active_timer(joyride_timer_info_t *out);
int  joyride_savegame_chapter_progress(int32_t *score_out, int32_t *goal_out, int *missions_left_out, int *missions_total_out);
typedef struct {
    char    tag[24];            /* "[DRIVE IN]", "[NEED CAR]", "[WRONG VEHICLE]", "[ON FOOT]", "[PICK UP]", "[STOP NEAR]", "[STEAL CAR]", "[KILL]", "[DESTROY]" */
    uint8_t tag_rgb[3];         /* accent RGB for action tag badge */
    int     has_z;              /* 1 if target_wz & player_wz are valid */
    float   target_wz;          /* guest Z (increases downward: street=255, overpass=191, underpass=319) */
    float   player_wz;          /* current player guest Z */
    int     has_apron;          /* 1 if targeting a garage/roller-door block face */
    float   apron_wx, apron_wy, apron_wz; /* world center of activation tile in front of shutter */
    float   entry_dx, entry_dy;           /* unit vector pointing straight into the shutter seam */
    int     door_ok;            /* 1 if player state/vehicle satisfies the door, 0 if rejected/on-foot */
} joyride_waypoint_info_t;
int  joyride_savegame_inspect_waypoint(int slot, float obj_wx, float obj_wy, joyride_waypoint_info_t *out);
int  joyride_savegame_resolve_idle_phone(float *wx_io, float *wy_io);
/* the pause menu (overlay.c) */
void joyride_pause_toggle(void);
int  joyride_pause_open(void);
void joyride_overlay_dirty(void);
int  joyride_quit_asking(void);                 /* the game's "Ya want out?" is up, from the menu's Quit */
int  joyride_pad_in_play(void);
void joyride_screen_snapshot(const char *dir);     /* the next frame presented, saved there */                /* each pump: the pad in menus (pad.c) */
void joyride_map_init(const char *install_root, const char *data_dir);
/* the picture around the menus on wide screens (src/platform/backdrop.c) */
void joyride_backdrop_init(const char *data_dir);
int joyride_backdrop(const uint8_t **bgra, int *w, int *h);
int joyride_movie_playing(void);                /* the intro movie is on the screen (smack.c) */
void joyride_map_toggle(void);
int  joyride_map_open(void);
int  joyride_map_state(float view[3], int *follow, float *zoom);
void joyride_map_control(float pan_x, float pan_y, float zoom_delta, int recenter);
void joyride_map_wheel(float ticks);
const char *joyride_map_city_label(void);
int  joyride_player_heading(float *angle_rad);
void joyride_camera_zoom(int dir);
void joyride_camera_zoom_reset(void);
int  joyride_zoom_get_index(void);
void joyride_zoom_set_index(int idx, int snap);
float joyride_zoom_level(void);                /* the zoom chosen: how much bigger the street, 1 as the game has it */
float joyride_autozoom_factor(void);           /* speed-adaptive vehicle zoom multiplier (<= 1.0) */
void joyride_autozoom_step_speed(float speed_norm);
uint32_t joyride_zoom_height(uint32_t z);
void joyride_smooth_offset(float *x, float *y);
int  joyride_smooth_frame_kind(void);     /* the camera's rounding (smooth.c) */
int  joyride_smooth_sprite_drawn(uint32_t sprite_va, float out_xyz[3]);
int  joyride_smooth_sprite_pose(uint32_t sprite_va, float out_xyz[3], float *out_ang_rad);
int  joyride_camera_drawn_view(float out[8]);        /* vcx, vcy, vw, vh, cam_x, cam_y, cam_z_st, scale */
int  joyride_map_has_roof_above(int bx, int by, int player_z_px);
int  joyride_map_is_solid_wall(int bx, int by, int z_px);
typedef struct { float u, v; int kind; int discovered; } joyride_shop_t;   /* 0 spray, 1 bomb, 2 crane */
typedef struct { float u, v, uw, vh; char name[32]; } joyride_district_t;
typedef struct { float bx, by, in_x, in_y, out_x, out_y, dist_blk, wz; } joyride_turn_t;
int  joyride_map_districts(const joyride_district_t **out);
int  joyride_map_shops(const joyride_shop_t **out);
void joyride_map_reveal_all_shops(void);
int  joyride_map_nearest_shop(int kind, float *u_out, float *v_out, float *dist_m_out);
int  joyride_map_nearest_safe_curb(int bx, int by, int *wx_out, int *wy_out, int *wz_out);
void joyride_gps_set_waypoint(float u, float v, const char *label);
void joyride_gps_toggle_at_cursor(void);
void joyride_gps_clear_waypoint(void);
int  joyride_gps_waypoint(float *u_out, float *v_out, char *label_out, size_t cap);
int  joyride_gps_route(float pts[][2], int max_pts);
int  joyride_gps_turns(joyride_turn_t *out, int max_turns);
void joyride_gps_step(void);
void joyride_hw_offset(float *x, float *y);         /* for the draw's quads (hwrender.c) */         /* the play view (display.c) */
const uint8_t *joyride_map_picture(int *size, int *id);
int  joyride_map_dots(float player[2], float obj[][2], int max);

/* non-destructive mods folder & PNG texture overrides (hle_path_joyride.c) */
void joyride_mods_init(const char *install_root, const char *data_dir, const char *profile);
const char *joyride_mods_dir(void);
int  joyride_mods_count(void);
int  joyride_mods_resolve(const char *rel_or_name, char *out, size_t n);
int  joyride_mods_texture_png(uint64_t hash, char *out, size_t n);
int  joyride_mods_radio_dirs(char out_dirs[2][1024]);

/* mission guidance, briefing log, soft aim-assist & on-screen keyboard (guidance.c) */
void joyride_guidance_step(void);
void joyride_guidance_recall(void);

/* GTA1Plus gameplay modernizations & restorations (src/platform/gta1_plus.c) */
#define JOYRIDE_WPN_FIREBOMB 5u
typedef struct {
    float wx, wy, wz, lift_px, progress;
} joyride_firebomb_vis_t;
int      joyride_trams_enabled(void);
void     joyride_gta1_plus_menus(void);
void     joyride_gta1_plus_pre_step(uint32_t word);
void     joyride_gta1_plus_post_input(uint32_t word);
uint16_t joyride_gta1_real_armor(int p);           /* p < 0: active player */
void     joyride_gta1_set_real_armor(int p, uint16_t armor);
int      joyride_gta1_hearts_tenth(int p, int *flash_out, int *burning_out); /* 0..10 half-hearts (10 = 5 full hearts) */
uint8_t  joyride_gta1_firebomb_ammo(int p);
void     joyride_gta1_give_firebombs(int p, int add_ammo);
void     joyride_gta1_set_firebomb(int p, uint8_t ammo, int equipped);
uint32_t joyride_gta1_active_weapon(int p, uint8_t *ammo_out);  /* 0..5 */
int      joyride_gta1_select_weapon(int slot);                  /* 0..5 */
int      joyride_gta1_cycle_weapon(int dir);                    /* +1 next, -1 prev */
float    joyride_gta1_firebomb_target(float ox, float oy, int oz, float aim_ang, int *too_close_out);
int      joyride_gta1_flying_firebombs(joyride_firebomb_vis_t *out, int max_out);
int      joyride_lockon_target_pos(float *wx_out, float *wy_out);
int  joyride_brief_card_active(void);
int  joyride_brief_dismiss(void);
float joyride_guidance_pulse_boost(void);
enum { JOYRIDE_BRIEF_MISSION = 0, JOYRIDE_BRIEF_PAGER_TIP = 1 };
int  joyride_guidance_brief_count(void);
const char *joyride_guidance_brief(int idx);
int  joyride_guidance_brief_kind(int idx);
const char *joyride_guidance_pinned_brief(void);
void joyride_guidance_on_mission_reset(void);
int  joyride_hud_overlay_active(int in_play);
int  joyride_hud_overlay_draw(uint32_t *bgra, int w, int h, int src_pw, int src_ph, int in_play);
void joyride_guidance_cutaway(int w, int h, float cut0[4], float cut1[4]);
#define JOYRIDE_MAX_LIGHTS 28
typedef struct {
    float pos_rad[4];   /* u, v (0..1 screen UV), radius_uv_x, aspect_w_over_h */
    float col_int[4];   /* r, g, b, intensity */
    float dir_cone[4];  /* dir_x, dir_y (unit screen-pixel dir), cos_outer, cos_inner (-2 = omni radial) */
} joyride_gpu_light_t;
typedef struct {
    float ambient[4];   /* amb_r, amb_g, amb_b, mode (1=dusk, 2=night) */
    float meta[4];      /* n_lights, emissive_keep, aspect, time_s */
    joyride_gpu_light_t lights[JOYRIDE_MAX_LIGHTS];
} joyride_light_ubo_t;
typedef struct {
    float tod;              /* normalized 0.0..1.0 time of day (0.0=midnight, 0.25=dawn, 0.5=noon, 0.75=dusk) */
    float phase_w;          /* continuous lighting phase: 0.0=day, 1.0=dusk/dawn, 2.0=night */
    float amb[3];           /* 2D world ambient RGB multiplier */
    float emissive_keep;    /* self-emissive preservation strength (0..1) */
    float headlight_gain;   /* vehicle headlights & night emissive gain (0.0 in midday -> 1.15 at night) */
    float shadow_scale;     /* shadow intensity scalar across day/dusk/night */
    float sky_top[3];       /* 3dSen sky zenith RGB */
    float sky_hor[3];       /* 3dSen sky horizon / fog RGB */
    float v3d_amb_scale;    /* 3dSen ambient brightness scalar */
    uint8_t water_rgb[3];   /* 3dSen ocean plane RGB */
    int   lights_active;    /* 1 when headlights & night emissives are turned on */
    int   pass_active;      /* 1 when the 2D lighting shader pass should run */
} joyride_lighting_state_t;
void joyride_lighting_eval(joyride_lighting_state_t *out);
float joyride_lighting_tod(void);
int  joyride_collect_world_lights(int w, int h, joyride_light_ubo_t *ubo);
float joyride_aim_assist_gta1(uint32_t player_ped_id, int32_t px, int32_t py, float stick_angle_rad);
float joyride_lockon_gta1(uint32_t player_ped_id, int32_t px, int32_t py, float base_angle_rad, int snap_hold);
void joyride_gta2_record_ped_sprite(uint32_t sp, uint32_t step);
float joyride_aim_assist_gta2(uint32_t player_spr, int32_t px, int32_t py, float stick_angle_rad);
int  joyride_wheel_open(void);
void joyride_wheel_update(int open, float stick_x, float stick_y);
int  joyride_wheel_commit(void);
int  joyride_osk_open(void);
void joyride_osk_toggle(void);
void joyride_osk_close(void);
int  joyride_osk_pad(uint32_t buttons, uint32_t pressed, float lx, float ly);
void joyride_osk_pump(void);
void joyride_osk_backspace(void);
void joyride_quicksave_trigger(void);
void joyride_retry_ready_notify(int32_t wx, int32_t wy, int32_t wz);
int  joyride_retry_prompt_active(void);
int  joyride_retry_prompt_trigger(void);
int  joyride_retry_prompt_dismiss(void);
int  joyride_pager_open(void);
void joyride_pager_toggle(void);
void joyride_pager_close(void);
int  joyride_pager_pad(uint32_t buttons, uint32_t pressed, float lx, float ly);
int  joyride_pager_key(int sdl_scancode, int down, int repeat);
int  joyride_guidance_route_nearest_spray(void);

/* frames between the game's steps (smooth.c) */
extern int joyride_smooth;
uint32_t joyride_smooth_steps(void);
void joyride_smooth_wait(void);
void joyride_smooth_redraw_paused(void);
int  joyride_smooth_skip(void);               /* the presenter: leave this flip out */
int  joyride_smooth_running(void);            /* drawing between steps now */
extern uint64_t joyride_perf_ns[4];             /* screen_sdl3.c: hook, pacing, swapchain wait (ns) */
uint64_t joyride_smooth_target(uint64_t *deadline);   /* the presenter: this flip's slot, or 0 */

/* the in-game settings overlay (src/platform/overlay.c) */
enum {
    JOYRIDE_CRT_OFF = 0,
    JOYRIDE_CRT_SCANLINES = 1,
    JOYRIDE_CRT_TRINITRON = 2,
    JOYRIDE_CRT_ARCADE = 3,
    JOYRIDE_CRT_COUNT = 4
};
enum {
    JOYRIDE_FILTER_SHARP = 0,
    JOYRIDE_FILTER_BILINEAR = 1,
    JOYRIDE_FILTER_SHARP_HD = 2,
    JOYRIDE_FILTER_XBR = 3,
    JOYRIDE_FILTER_COUNT = 4
};
enum {
    JOYRIDE_AUTOZOOM_STEADY = 0,
    JOYRIDE_AUTOZOOM_CLASSIC = 1,
    JOYRIDE_AUTOZOOM_SUBTLE = 2,
    JOYRIDE_AUTOZOOM_COUNT = 3
};
enum {
    JOYRIDE_LIGHT_DAY = 0,
    JOYRIDE_LIGHT_DUSK = 1,
    JOYRIDE_LIGHT_NIGHT = 2,
    JOYRIDE_LIGHT_AUTO = 3,
    JOYRIDE_LIGHT_COUNT = 4
};
enum {
    JOYRIDE_VIEW_CLASSIC = 0,
    JOYRIDE_VIEW_CHASE   = 1,
    JOYRIDE_VIEW_FIRST   = 2,
    JOYRIDE_VIEW_COUNT   = 3
};
enum {
    JOYRIDE_RES_AUTO    = 0,   /* Auto Full Screen: matches active display (16:10 laptop or 16:9 HDMI TV) */
    JOYRIDE_RES_SCALE1X = 1,   /* 1x Base (~480p full-screen widescreen at active display aspect) */
    JOYRIDE_RES_SCALE2X = 2,   /* 2x Render (~720p/800p full-screen widescreen at active display aspect) */
    JOYRIDE_RES_SCALE3X = 3,   /* 3x Render (~1050p/1080p full-screen widescreen at active display aspect) */
    JOYRIDE_RES_LAPTOP  = 4,   /* 2560 x 1600 (MacBook 16:10 Native) */
    JOYRIDE_RES_TV1080P = 5,   /* 1920 x 1080 (1080p TV 16:9 Native) */
    JOYRIDE_RES_CLASSIC = 6,   /* 1024 x 768 / 640 x 480 (Classic 4:3) */
    JOYRIDE_RES_CUSTOM  = 7    /* Explicit custom WxH from JOYRIDE_RES env */
};
#define JOYRIDE_EXIT_DESKTOP 42
typedef struct {
    int res_w, res_h;       /* screen size in play, 0 = the game's own (1024x768) */
    int res_mode;           /* JOYRIDE_RES_* preset (default JOYRIDE_RES_AUTO) */
    int fov;                /* camera zoom / viewable city area index (0..7, default 4 = 100%) */
    int filter;             /* texture filtering (0 sharp, 1 bilinear, 2 sharp-hd, 3 xbr) */
    int scaling;            /* presenter scaling mode, index into its list */
    int fullscreen;
    int smooth;             /* frames between the game's steps (smooth.c) */
    int hwrender;           /* the world drawn by the GPU (hwrender.c) */
    int controls_modern;    /* the controller scheme (pad.c) */
    int hud;                /* HUD size with the GPU renderer: 0 auto, else that many times */
    int driveby;            /* drive-bys: 0 as the game (London 1961's missions), 1 always */
    int retry;              /* a failed mission is put back, to start again (savegame.c) */
    int timer_2x;           /* double mission & timed-event timers under 3 min (GTA1/London) */
    int vsync;              /* the presenter waits for the display (no tearing) */
    char language;          /* GTA2: its text, data/<letter>.gxt (e English, s Spanish, ...) */
    uint32_t cheats;        /* GTA2: the game's debug flags joyride sets, a bit each (gta2.c) */
    int fps;                /* GTA2: frames a second, 30 (the game's steps) or more between them */
    int crt;                /* CRT / Scanlines post-process (0 off, 1 scanlines, 2 trinitron, 3 arcade) */
    int voodoo;             /* 3dfx Voodoo 1 16-bit RGB565 Bayer dither + RAMDAC stage (stackable with CRT) */
    int lighting;           /* GTA 2-style dynamic Metal lighting (0 day, 1 dusk, 2 night, 3 auto cycle) */
    int day_night_mins;     /* real-time minutes per full 24h loop in Auto lighting mode (default 20) */
    int airplay;            /* AirPlay / wireless TV mode: 1080p cap, 4:2:0-safe CRT, 60Hz VSync & +0.5-step low-lag lead */
    int rumble;             /* DualShock 4 haptic rumble + reactive lightbar LED */
    uint32_t gta1_cheats;   /* GTA1 / London: live cheats bitmask (debug.c) */
    int radar;              /* live circular corner minimap / radar (0 off, 1 corner, 2 large) */
    int guidance;           /* prominent mission beacons, target reticles & distance badges */
    int autozoom;           /* speed-adaptive vehicle camera auto-zoom */
    int aimassist;          /* narrow +/-15 deg on-foot soft aim-assist */
    int mods;               /* non-destructive mods/<profile>/ folder overlay */
    int pitch;              /* angled 3D oblique camera pitch (0 classic, 1 subtle 12°, 2 Chinatown 18°) */
    int lookahead;          /* dynamic high-speed velocity camera look-ahead */
    int steer_mode;         /* car steering: 0 hood-relative (classic), 1 screen-relative (stick-point, default) */
    int steer_assist;       /* road-grid cardinal auto-centering steering assist */
    int handling;           /* car handling: 1 modern (analog steer, L2 brake-hold, traction/spin damp), 0 classic 1997 */
    int takedowns;          /* Burnout-style police cruiser takedowns reduce wanted heads */
    int audio_cues;         /* directional off-screen police siren & gunfire threat indicators */
    int combat_hud;         /* laser sight, rocket blast ring, ammo/armor HUD & L1 weapon wheel */
    int forgiving;          /* softened Busted/Wasted weapon & multiplier penalties (GTA1/London) */
    int tame_alarms;        /* shorten & soften shrill GTA1 car alarms & payphone rings */
    int hearts;             /* 5-heart on-foot health buffer + Stop, Drop & Roll fire extinguish (GTA1/London) */
    int smash_props;        /* drive-through thin street furniture: poles/signs/hydrants (GTA1/London) */
    int trams;              /* restore DMA Design's cut San Andreas streetcars/trams (GTA1) */
    int view3d;             /* 3dSen-style 3D perspective camera (0 classic, 1 3rd-person chase, 2 1st-person) */
    int debug_render;       /* diagnostic overlays / vehicle wireframe gizmos (off by default) */
} joyride_settings;
extern joyride_settings joyride_cfg;
void joyride_quit_to_os(int to_desktop);        /* save cfg, stop pad/dplay, exit cleanly */
const char *joyride_crt_key(int mode);
const char *joyride_crt_label(int mode);
const char *joyride_filter_key(int mode);
const char *joyride_filter_label(int mode);
const char *joyride_radar_key(int mode);
const char *joyride_radar_label(int mode);
const char *joyride_pitch_key(int mode);
const char *joyride_pitch_label(int mode);
const char *joyride_aimassist_key(int mode);
const char *joyride_aimassist_label(int mode);
const char *joyride_autozoom_key(int mode);
const char *joyride_autozoom_label(int mode);
const char *joyride_lighting_key(int mode);
const char *joyride_lighting_label(int mode);
const char *joyride_view3d_key(int mode);
const char *joyride_view3d_label(int mode);

/* 3dSen-style 3D perspective world & voxel-sprite renderer (src/platform/view3d.c) */
#define JOYRIDE_V3D_KEYED    2u
#define JOYRIDE_V3D_BLEND    4u
#define JOYRIDE_V3D_EMISSIVE 64u
#define JOYRIDE_V3D_UNTEX    128u
typedef struct {
    float x, y, z;          /* world position (wx, wy, z_up) */
    float u, v;             /* page texel coordinates (0..256) */
    uint16_t tlo_x, tlo_y;  /* texel clamp min inside 256x256 page */
    uint16_t thi_x, thi_y;  /* texel clamp max inside 256x256 page */
    uint32_t page, pal;     /* g_pages layer, g_pals row (or packed RGBA8 when UNTEX) */
    uint32_t mode;          /* JOYRIDE_V3D_* flags */
    float shade, alpha;     /* directional 3D face shading & alpha */
} joyride_v3d_vert_t;       /* 48 bytes exact */

typedef struct {
    float pos_rad[4];       /* wx, wy, z_up, radius */
    float col_int[4];       /* r, g, b, intensity */
} joyride_v3d_light_t;
#define JOYRIDE_V3D_MAX_LIGHTS 16

typedef struct {
    float sky_top[4];       /* zenith RGB + lighting mode (0 day, 1 dusk, 2 night) */
    float sky_hor[4];       /* horizon/fog RGB + time_s */
    float fog_prm[4];       /* fog_start, fog_end, filter_mode, n_lights */
    float cam_pos[4];       /* cam_x, cam_y, cam_z_up, ambient_scale */
    joyride_v3d_light_t lights[JOYRIDE_V3D_MAX_LIGHTS];
} joyride_v3d_fs_ubo_t;

int  joyride_view3d_active(void);
void joyride_view3d_cycle(void);
void joyride_view3d_look(float dyaw_rad, float dpitch_rad, int reset_behind);
int  joyride_view3d_yaw(float *yaw_rad_out);
int  joyride_view3d_project(float wx, float wy, float wz_guest, int sw, int sh, float *sx_out, float *sy_out);
int  joyride_view3d_build(int sw, int sh,
                          const joyride_v3d_vert_t **opaque_out, int *n_opaque_out,
                          const joyride_v3d_vert_t **blend_out,  int *n_blend_out,
                          float mvp_col_major[16], joyride_v3d_fs_ubo_t *fs_ubo);
void joyride_toast(const char *fmt, ...);
int  joyride_toast_active(void);
const char *joyride_toast_text(uint8_t *alpha_out);
int  joyride_toast_draw(uint32_t *bgra, int w, int h);
void joyride_config_load(const char *path);   /* then the JOYRIDE_* overrides */
void joyride_config_save(void);
int  joyride_overlay_open(void);
int  joyride_overlay_key(int sdl_scancode, int down, int repeat);   /* 1 = consumed */
void joyride_overlay_draw(uint32_t *bgra, int w, int h);
void joyride_overlay_display_changed(void);
void joyride_safe_point(void);                 /* each frame in play (0x47DC80) */

/* the presenter's side (screen_sdl3.c) */
int  joyride_screen_scaling(int set);          /* set < 0: just read */
const char *joyride_screen_scaling_name(int i); /* NULL past the last */
const char *joyride_screen_scaling_label(int i); /* user-facing label in F1 */
int  joyride_screen_fullscreen(int set);
void joyride_screen_vsync(int on);             /* wait for the display, or not */
void joyride_screen_refresh(void);             /* show the current frame again */
uint64_t joyride_screen_frame_ns(void);        /* frame time at the cap, 0 = uncapped */
int  joyride_screen_gpu_filter(void);          /* the presenter can filter on the GPU */
int  joyride_screen_hwrender(void);
int  joyride_screen_crt_ok(void);              /* native Metal CRT post-process available */
int  joyride_screen_hud_scale(int h);          /* the HUD's size for a picture h rows high */            /* ... and draw the world (hardware renderer) */       /* when a paced flip can next show (SDL ns) */
void joyride_screen_key(int sdl_scancode, int down);   /* as if from the keyboard */

/* 1 while joyride's Flip marks the primary (src/platform/screen_sdl3.c) */
extern int joyride_flipping;

#endif
