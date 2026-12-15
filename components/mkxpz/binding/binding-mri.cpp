/*
 ** binding-mri.cpp
 **
 ** This file is part of mkxp.
 **
 ** Copyright (C) 2013 - 2021 Amaryllis Kulla <ancurio@mapleshrine.eu>
 **
 ** mkxp is free software: you can redistribute it and/or modify
 ** it under the terms of the GNU General Public License as published by
 ** the Free Software Foundation, either version 2 of the License, or
 ** (at your option) any later version.
 **
 ** mkxp is distributed in the hope that it will be useful,
 ** but WITHOUT ANY WARRANTY; without even the implied warranty of
 ** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 ** GNU General Public License for more details.
 **
 ** You should have received a copy of the GNU General Public License
 ** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "audio/audio.h"
#include "filesystem/filesystem.h"
#include "display/graphics.h"
#include "display/font.h"
#include "system/system.h"

#include "util/util.h"
#include "util/sdl-util.h"
#include "util/debugwriter.h"
#include "util/boost-hash.h"
#include "util/exception.h"
#include "util/encoding.h"

#include "config.h"

#include "binding-util.h"
#include "binding.h"

#include "sharedstate.h"
#include "eventthread.h"

#include <vector>
#include "util/rapidcsv.h"

extern "C" {
#include <ruby.h>

#if RAPI_FULL >= 190
#include <ruby/encoding.h>
#endif
}

#ifdef __WIN32__
#include "binding-mri-win32.h"
#endif

#include <assert.h>
#include <string>
#include <zlib.h>

#include <SDL_cpuinfo.h>
#include <SDL_filesystem.h>
#include <SDL_loadso.h>
#include <SDL_power.h>

/* Runa patch #74 (RUNA-593): defined with C linkage in src/display/bitmap.cpp.
 * Declared here at file scope for the same reason -- a block-scope `extern'
 * inside a C++ function is a C++ declaration and mangles the function name
 * (the first iOS link of #74 failed on exactly that). */
extern "C" {
    int runa_blt_fetch_state(void);
    extern unsigned long runa_blt_fetch_calls, runa_blt_copy_calls;
    extern int runa_blt_fetch_failed;
}

/* Runa patch #83 (RUNA-748): H-Mode7 for a fan game that ships it.
 * The game calls its own native library (hm7_* functions) through Win32API.
 * Runa answers those with its renderer in ios/Runner/hm7, reached through the
 * RunaHM7 module defined below, and only in a session where the Runner says
 * H-Mode7 is on (runa_hm7_enabled, from --dart-define=RUNA_HM7). Every symbol
 * is WEAK: a binary without the Runner's hm7 code (or without the flag) gets
 * no RunaHM7 module, and nothing else in this file changes. */
extern "C" {
    int runa_hm7_enabled(void) __attribute__((weak));
    int64_t hm7_abi_version(void) __attribute__((weak));
    const char *hm7_last_error(void) __attribute__((weak));
    int64_t hm7_image_create(const uint8_t *, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_image_update(int64_t, const uint8_t *, int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_image_free(int64_t) __attribute__((weak));
    int64_t hm7_ctx_create(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_ctx_destroy(int64_t) __attribute__((weak));
    int64_t hm7_set_option(int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_set_tileset(int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_set_autotile(int64_t, int64_t, int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_set_tiletable(int64_t, const uint8_t *, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_set_combos(int64_t, const uint8_t *, int64_t) __attribute__((weak));
    int64_t hm7_map_set_animated(int64_t, const uint8_t *, int64_t) __attribute__((weak));
    int64_t hm7_map_add_texture(int64_t, int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_set_texture_auto(int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_build(int64_t, int64_t, int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_map_animate(int64_t, const uint8_t *) __attribute__((weak));
    int64_t hm7_compute(int64_t, const uint8_t *, int64_t, int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_render(int64_t, uint8_t *, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, const uint8_t *, int64_t) __attribute__((weak));
    int64_t hm7_row_zoom(int64_t, int64_t) __attribute__((weak));
    int64_t hm7_heightmap_get(int64_t, int64_t, int64_t) __attribute__((weak));
    int64_t hm7_stats(void) __attribute__((weak));
}
RB_METHOD(runaHm7Call);

extern const char module_rpg1[];
extern const char module_rpg2[];
extern const char module_rpg3[];

static VALUE topSelf;
/* Runa patch #73 (RUNA-590): the real top-level `self` (`main`), always, in
 * addition to `topSelf`, which stays exactly what upstream set it to. */
static VALUE runaRealTopSelf = Qnil;
static unsigned long runaTopSelfFixed  = 0;
static unsigned long runaTopSelfLegacy = 0;

static void mriBindingExecute();
static void mriBindingTerminate();
static void mriBindingReset();

ScriptBinding scriptBindingImpl = {mriBindingExecute, mriBindingTerminate,
    mriBindingReset};

ScriptBinding *scriptBinding = &scriptBindingImpl;

void tableBindingInit();
void etcBindingInit();
void fontBindingInit();
void bitmapBindingInit();
void spriteBindingInit();
void viewportBindingInit();
void planeBindingInit();
void windowBindingInit();
void tilemapBindingInit();
void windowVXBindingInit();
void tilemapVXBindingInit();

void inputBindingInit();
void audioBindingInit();
void graphicsBindingInit();

void fileIntBindingInit();

#ifdef MKXPZ_MINIFFI
void MiniFFIBindingInit();
#endif

#ifdef MKXPZ_STEAM
void CUSLBindingInit();
#endif

void httpBindingInit();

RB_METHOD(mkxpDelta);
RB_METHOD(runaSetArchiveMagic);
RB_METHOD(runaGetArchiveMagic);
extern uint32_t gRunaRgssMagic;
RB_METHOD(mriPrint);
RB_METHOD(mriP);
RB_METHOD(mkxpDataDirectory);
RB_METHOD(mkxpSetTitle);
RB_METHOD(mkxpGetTitle);
RB_METHOD(mkxpDesensitize);
RB_METHOD(mkxpPuts);

RB_METHOD(mkxpPlatform);
RB_METHOD(mkxpIsMacHost);
RB_METHOD(mkxpIsWindowsHost);
RB_METHOD(mkxpIsLinuxHost);
RB_METHOD(mkxpIsUsingRosetta);
RB_METHOD(mkxpIsUsingWine);
RB_METHOD(mkxpIsReallyMacHost);
RB_METHOD(mkxpIsReallyLinuxHost);
RB_METHOD(mkxpIsReallyWindowsHost);

RB_METHOD(mkxpUserLanguage);
RB_METHOD(mkxpUserName);
RB_METHOD(mkxpGameTitle);
RB_METHOD(mkxpPowerState);
RB_METHOD(mkxpSettingsMenu);
RB_METHOD(mkxpCpuCount);
RB_METHOD(mkxpSystemMemory);
RB_METHOD(mkxpReloadPathCache);
RB_METHOD(mkxpAddPath);
RB_METHOD(mkxpRemovePath);
RB_METHOD(mkxpFileExists);
RB_METHOD(mkxpLaunch);

RB_METHOD(mkxpGetJSONSetting);
RB_METHOD(mkxpSetJSONSetting);
RB_METHOD(mkxpGetAllJSONSettings);

RB_METHOD(mkxpSetDefaultFontFamily);

RB_METHOD(mriRgssMain);
RB_METHOD(mriRgssStop);
RB_METHOD(_kernelCaller);

RB_METHOD(mkxpStringToUTF8);
RB_METHOD(mkxpStringToUTF8Bang);

VALUE json2rb(json5pp::value const &v);
json5pp::value rb2json(VALUE v);

RB_METHOD(mkxpParseCSV);

static void mriBindingInit() {
    tableBindingInit();
    etcBindingInit();
    fontBindingInit();
    bitmapBindingInit();
    spriteBindingInit();
    viewportBindingInit();
    planeBindingInit();
    
    if (rgssVer == 1) {
        windowBindingInit();
        tilemapBindingInit();
    } else {
        windowVXBindingInit();
        tilemapVXBindingInit();
    }
    
    inputBindingInit();
    audioBindingInit();
    graphicsBindingInit();
    
    fileIntBindingInit();
    
#ifdef MKXPZ_MINIFFI
    MiniFFIBindingInit();
#endif
    
#ifdef MKXPZ_STEAM
    CUSLBindingInit();
#endif
    
    httpBindingInit();
    
    if (rgssVer >= 3) {
        _rb_define_module_function(rb_mKernel, "rgss_main", mriRgssMain);
        _rb_define_module_function(rb_mKernel, "rgss_stop", mriRgssStop);
        
        _rb_define_module_function(rb_mKernel, "msgbox", mriPrint);
        _rb_define_module_function(rb_mKernel, "msgbox_p", mriP);
        
        rb_define_global_const("RGSS_VERSION", rb_utf8_str_new_cstr("3.0.1"));
    } else {
        _rb_define_module_function(rb_mKernel, "print", mriPrint);
        _rb_define_module_function(rb_mKernel, "p", mriP);
        
        rb_define_alias(rb_singleton_class(rb_mKernel), "_mkxp_kernel_caller_alias",
                        "caller");
        _rb_define_module_function(rb_mKernel, "caller", _kernelCaller);
    }
    
    if (rgssVer == 1)
        rb_eval_string(module_rpg1);
    else if (rgssVer == 2)
        rb_eval_string(module_rpg2);
    else if (rgssVer == 3)
        rb_eval_string(module_rpg3);
    else
        assert(!"unreachable");
    
    /* Runa patch #75 (RUNA-665): JoiPlay-fork name for the RGSSAD key. */
    VALUE runaMkxp = rb_define_module("MKXP");
    _rb_define_module_function(runaMkxp, "set_archive_magic", runaSetArchiveMagic);
    _rb_define_module_function(runaMkxp, "archive_magic", runaGetArchiveMagic);

    /* Runa patch #83 (RUNA-748): see the declarations at the top. */
    if (runa_hm7_enabled && runa_hm7_enabled() && hm7_abi_version) {
        VALUE runaHm7 = rb_define_module("RunaHM7");
        _rb_define_module_function(runaHm7, "call", runaHm7Call);
    }

    VALUE mod = rb_define_module("System");
    _rb_define_module_function(mod, "delta", mkxpDelta);
    _rb_define_module_function(mod, "uptime", mkxpDelta);
    _rb_define_module_function(mod, "data_directory", mkxpDataDirectory);
    _rb_define_module_function(mod, "set_window_title", mkxpSetTitle);
    _rb_define_module_function(mod, "window_title", mkxpGetTitle);
    _rb_define_module_function(mod, "window_title=", mkxpSetTitle);
    _rb_define_module_function(mod, "show_settings", mkxpSettingsMenu);
    _rb_define_module_function(mod, "puts", mkxpPuts);
    _rb_define_module_function(mod, "desensitize", mkxpDesensitize);
    _rb_define_module_function(mod, "platform", mkxpPlatform);
    
    _rb_define_module_function(mod, "is_mac?", mkxpIsMacHost);
    _rb_define_module_function(mod, "is_rosetta?", mkxpIsUsingRosetta);
    
    _rb_define_module_function(mod, "is_linux?", mkxpIsLinuxHost);
    
    _rb_define_module_function(mod, "is_windows?", mkxpIsWindowsHost);
    _rb_define_module_function(mod, "is_wine?", mkxpIsUsingWine);
    _rb_define_module_function(mod, "is_really_mac?", mkxpIsReallyMacHost);
    _rb_define_module_function(mod, "is_really_linux?", mkxpIsReallyLinuxHost);
    _rb_define_module_function(mod, "is_really_windows?", mkxpIsReallyWindowsHost);
    
    
    _rb_define_module_function(mod, "user_language", mkxpUserLanguage);
    _rb_define_module_function(mod, "user_name", mkxpUserName);
    _rb_define_module_function(mod, "game_title", mkxpGameTitle);
    _rb_define_module_function(mod, "power_state", mkxpPowerState);
    _rb_define_module_function(mod, "nproc", mkxpCpuCount);
    _rb_define_module_function(mod, "memory", mkxpSystemMemory);
    _rb_define_module_function(mod, "reload_cache", mkxpReloadPathCache);
    _rb_define_module_function(mod, "mount", mkxpAddPath);
    _rb_define_module_function(mod, "unmount", mkxpRemovePath);
    _rb_define_module_function(mod, "file_exist?", mkxpFileExists);
    _rb_define_module_function(mod, "launch", mkxpLaunch);
    
    _rb_define_module_function(mod, "default_font_family=", mkxpSetDefaultFontFamily);
    
    _rb_define_module_function(mod, "parse_csv", mkxpParseCSV);
    
    _rb_define_method(rb_cString, "to_utf8", mkxpStringToUTF8);
    _rb_define_method(rb_cString, "to_utf8!", mkxpStringToUTF8Bang);
    
    VALUE cmod = rb_define_module("CFG");
    _rb_define_module_function(cmod, "[]", mkxpGetJSONSetting);
    _rb_define_module_function(cmod, "[]=", mkxpSetJSONSetting);
    _rb_define_module_function(cmod, "to_hash", mkxpGetAllJSONSettings);
    
    /* Load global constants */
    rb_gv_set("MKXP", Qtrue);
    
    VALUE debug = rb_bool_new(shState->config().editor.debug);
    if (rgssVer == 1)
        rb_gv_set("DEBUG", debug);
    else if (rgssVer >= 2)
        rb_gv_set("TEST", debug);
    
    rb_gv_set("BTEST", rb_bool_new(shState->config().editor.battleTest));
    
#ifdef MKXPZ_BUILD_XCODE
    std::string version = std::string(MKXPZ_VERSION "/") + getPlistValue("GIT_COMMIT_HASH");
    VALUE vers = rb_utf8_str_new_cstr(version.c_str());
#else
    VALUE vers = rb_utf8_str_new_cstr(MKXPZ_VERSION "/" MKXPZ_GIT_HASH);
#endif
    rb_str_freeze(vers);
    rb_define_const(mod, "VERSION", vers);
    
    // Automatically load zlib if it's present -- the correct way this time
    int state;
    rb_eval_string_protect("require('zlib') if !Kernel.const_defined?(:Zlib)", &state);
    if (state) {
        Debug() << "Could not load Zlib. If this is important, make sure Ruby was built with static extensions, or that"
        << ((MKXPZ_PLATFORM == MKXPZ_PLATFORM_MACOS) ? "zlib.bundle" : "zlib.so")
        << "is present and reachable by Ruby's loadpath.";
    }
    
    // Set $stdout and its ilk accordingly on Windows
    // I regret teaching you that word
#ifdef __WIN32__
    if (shState->config().winConsole)
        configureWindowsStreams();
#endif
}

static void showMsg(const std::string &msg) {
    shState->eThread().showMessageBox(msg.c_str());
}

static void printP(int argc, VALUE *argv, const char *convMethod,
                   const char *sep) {
    VALUE dispString = rb_str_buf_new(128);
    ID conv = rb_intern(convMethod);
    
    for (int i = 0; i < argc; ++i) {
        VALUE str = rb_funcall2(argv[i], conv, 0, NULL);
        rb_str_buf_append(dispString, str);
        
        if (i < argc)
            rb_str_buf_cat2(dispString, sep);
    }
    
    showMsg(RSTRING_PTR(dispString));
}


RB_METHOD_GUARD(mriPrint) {
    RB_UNUSED_PARAM;
    
    printP(argc, argv, "to_s", "");
    
    shState->checkShutdown();
    shState->checkReset();
    
    return Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD_GUARD(mriP) {
    RB_UNUSED_PARAM;
    
    printP(argc, argv, "inspect", "\n");
    
    shState->checkShutdown();
    shState->checkReset();
    
    return Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD(runaSetArchiveMagic) {
    RB_UNUSED_PARAM;
    VALUE v;
    rb_scan_args(argc, argv, "1", &v);
    /* Accept any Integer; a Bignum or a negative one is taken modulo 2^32,
     * which is how the key is used (uint32 arithmetic throughout). */
    gRunaRgssMagic = (uint32_t)(NUM2ULL(rb_funcall(v, rb_intern("&"), 1, ULL2NUM(0xFFFFFFFFULL))));
    return v;
}

/* Runa patch #83 (RUNA-748): RunaHM7.call(name, *args). Arguments arrive the
 * way MiniFFI would pass them: an Integer as its low 64 bits, a String as a
 * pointer to its own bytes (hm7_render writes the frame into the game's
 * buffer string), nil as NULL. The return is read UNSIGNED, as MiniFFI does:
 * the game's HM7.check relies on a failure (-1) arriving as 2**64-1. */
typedef uint64_t (*RunaHm7F0)();
typedef uint64_t (*RunaHm7F1)(uint64_t);
typedef uint64_t (*RunaHm7F2)(uint64_t, uint64_t);
typedef uint64_t (*RunaHm7F3)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (*RunaHm7F4)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*RunaHm7F5)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*RunaHm7F6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*RunaHm7F9)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*RunaHm7F10)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

struct RunaHm7Fn { const char *name; void *fn; int arity; };

static uint64_t runaHm7Arg(VALUE v) {
    if (NIL_P(v)) return 0;
    if (RB_TYPE_P(v, T_STRING)) {
        if (!OBJ_FROZEN(v)) rb_str_modify(v);
        return (uint64_t)(uintptr_t)RSTRING_PTR(v);
    }
    if (v == Qtrue) return 1;
    if (v == Qfalse) return 0;
    VALUE i = rb_to_int(v);
    return NUM2ULL(rb_funcall(i, rb_intern("&"), 1, ULL2NUM(0xFFFFFFFFFFFFFFFFULL)));
}

RB_METHOD(runaHm7Call) {
    RB_UNUSED_PARAM;
    static const RunaHm7Fn table[] = {
        {"hm7_abi_version", (void *)hm7_abi_version, 0},
        {"hm7_last_error", (void *)hm7_last_error, 0},
        {"hm7_image_create", (void *)hm7_image_create, 3},
        {"hm7_image_update", (void *)hm7_image_update, 5},
        {"hm7_image_free", (void *)hm7_image_free, 1},
        {"hm7_ctx_create", (void *)hm7_ctx_create, 9},
        {"hm7_ctx_destroy", (void *)hm7_ctx_destroy, 1},
        {"hm7_set_option", (void *)hm7_set_option, 3},
        {"hm7_map_set_tileset", (void *)hm7_map_set_tileset, 3},
        {"hm7_map_set_autotile", (void *)hm7_map_set_autotile, 5},
        {"hm7_map_set_tiletable", (void *)hm7_map_set_tiletable, 4},
        {"hm7_map_set_combos", (void *)hm7_map_set_combos, 3},
        {"hm7_map_set_animated", (void *)hm7_map_set_animated, 3},
        {"hm7_map_add_texture", (void *)hm7_map_add_texture, 4},
        {"hm7_map_set_texture_auto", (void *)hm7_map_set_texture_auto, 2},
        {"hm7_map_build", (void *)hm7_map_build, 5},
        {"hm7_map_animate", (void *)hm7_map_animate, 2},
        {"hm7_compute", (void *)hm7_compute, 6},
        {"hm7_render", (void *)hm7_render, 10},
        {"hm7_row_zoom", (void *)hm7_row_zoom, 2},
        {"hm7_heightmap_get", (void *)hm7_heightmap_get, 3},
        {"hm7_stats", (void *)hm7_stats, 0},
    };
    if (argc < 1)
        rb_raise(rb_eArgError, "RunaHM7.call needs a function name");
    VALUE vname = rb_obj_as_string(argv[0]);
    const char *name = StringValueCStr(vname);
    const RunaHm7Fn *f = 0;
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (!strcmp(table[i].name, name)) { f = &table[i]; break; }
    if (!f || !f->fn)
        rb_raise(rb_eRuntimeError, "H-Mode7: no function named %s", name);
    if (argc - 1 != f->arity)
        rb_raise(rb_eArgError, "H-Mode7: %s takes %d arguments, got %d", name, f->arity, argc - 1);
    uint64_t a[10] = {0};
    for (int i = 0; i < f->arity; i++) a[i] = runaHm7Arg(argv[i + 1]);
    if (f->fn == (void *)hm7_last_error) {
        const char *msg = hm7_last_error();
        return rb_str_new_cstr(msg ? msg : "");
    }
    uint64_t r = 0;
    switch (f->arity) {
        case 0: r = ((RunaHm7F0)f->fn)(); break;
        case 1: r = ((RunaHm7F1)f->fn)(a[0]); break;
        case 2: r = ((RunaHm7F2)f->fn)(a[0], a[1]); break;
        case 3: r = ((RunaHm7F3)f->fn)(a[0], a[1], a[2]); break;
        case 4: r = ((RunaHm7F4)f->fn)(a[0], a[1], a[2], a[3]); break;
        case 5: r = ((RunaHm7F5)f->fn)(a[0], a[1], a[2], a[3], a[4]); break;
        case 6: r = ((RunaHm7F6)f->fn)(a[0], a[1], a[2], a[3], a[4], a[5]); break;
        case 9: r = ((RunaHm7F9)f->fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]); break;
        case 10: r = ((RunaHm7F10)f->fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9]); break;
        default: rb_raise(rb_eRuntimeError, "H-Mode7: %s has an unsupported arity", name);
    }
    return ULL2NUM(r);
}

RB_METHOD(runaGetArchiveMagic) {
    RB_UNUSED_PARAM;
    return ULL2NUM(gRunaRgssMagic);
}

RB_METHOD(mkxpDelta) {
    RB_UNUSED_PARAM;
    return rb_float_new(shState->runTime());
}

RB_METHOD(mkxpDataDirectory) {
    RB_UNUSED_PARAM;
    
    const std::string &path = shState->config().customDataPath;
    const char *s = path.empty() ? "." : path.c_str();
    
    std::string s_nml = shState->fileSystem().normalize(s, 1, 1);
    VALUE ret = rb_utf8_str_new_cstr(s_nml.c_str());
    
    return ret;
}

RB_METHOD(mkxpSetTitle) {
    RB_UNUSED_PARAM;
    
    VALUE s;
    rb_scan_args(argc, argv, "1", &s);
    SafeStringValue(s);
    
    shState->eThread().requestWindowRename(RSTRING_PTR(s));
    return s;
}

RB_METHOD(mkxpGetTitle) {
    RB_UNUSED_PARAM;
    
    rb_check_argc(argc, 0);
    
    return rb_utf8_str_new_cstr(SDL_GetWindowTitle(shState->sdlWindow()));
}

RB_METHOD(mkxpDesensitize) {
    RB_UNUSED_PARAM;
    
    VALUE filename;
    rb_scan_args(argc, argv, "1", &filename);
    SafeStringValue(filename);
    
    return rb_utf8_str_new_cstr(
                                shState->fileSystem().desensitize(RSTRING_PTR(filename)));
}

RB_METHOD(mkxpPuts) {
    RB_UNUSED_PARAM;
    
    const char *str;
    rb_get_args(argc, argv, "z", &str RB_ARG_END);
    
    Debug() << str;
    
    return Qnil;
}

RB_METHOD(mkxpPlatform) {
    RB_UNUSED_PARAM;
    
#if MKXPZ_PLATFORM == MKXPZ_PLATFORM_MACOS
    std::string platform("macOS");
    
    if (mkxp_sys::isRosetta())
        platform += " (Rosetta)";
    
#elif MKXPZ_PLATFORM == MKXPZ_PLATFORM_WINDOWS
    std::string platform("Windows");
    
    if (mkxp_sys::isWine()) {
        platform += " (Wine - ";
        switch (mkxp_sys::getRealHostType()) {
            case mkxp_sys::WineHostType::Mac:
                platform += "macOS)";
                break;
            default:
                platform += "Linux)";
                break;
        }
    }
#else
    std::string platform("Linux");
#endif
    
    return rb_utf8_str_new_cstr(platform.c_str());
}

RB_METHOD(mkxpIsMacHost) {
    RB_UNUSED_PARAM;
    
    return rb_bool_new(MKXPZ_PLATFORM == MKXPZ_PLATFORM_MACOS);
}

RB_METHOD(mkxpIsUsingRosetta) {
    RB_UNUSED_PARAM;
    
    return rb_bool_new(mkxp_sys::isRosetta());
}

RB_METHOD(mkxpIsLinuxHost) {
    RB_UNUSED_PARAM;
    
    return rb_bool_new(MKXPZ_PLATFORM == MKXPZ_PLATFORM_LINUX);
}

RB_METHOD(mkxpIsWindowsHost) {
    RB_UNUSED_PARAM;
    
    return rb_bool_new(MKXPZ_PLATFORM == MKXPZ_PLATFORM_WINDOWS);
}

RB_METHOD(mkxpIsUsingWine) {
    RB_UNUSED_PARAM;
    return rb_bool_new(mkxp_sys::isWine());
}

RB_METHOD(mkxpIsReallyMacHost) {
    RB_UNUSED_PARAM;
    return rb_bool_new(mkxp_sys::getRealHostType() == mkxp_sys::WineHostType::Mac);
}

RB_METHOD(mkxpIsReallyLinuxHost) {
    RB_UNUSED_PARAM;
    return rb_bool_new(mkxp_sys::getRealHostType() == mkxp_sys::WineHostType::Linux);
}

RB_METHOD(mkxpIsReallyWindowsHost) {
    RB_UNUSED_PARAM;
    return rb_bool_new(mkxp_sys::getRealHostType() == mkxp_sys::WineHostType::Windows);
}

RB_METHOD(mkxpUserLanguage) {
    RB_UNUSED_PARAM;
    
    return rb_utf8_str_new_cstr(mkxp_sys::getSystemLanguage().c_str());
}

RB_METHOD(mkxpUserName) {
    RB_UNUSED_PARAM;
    
    // Using the Windows API isn't working with usernames that involve Unicode
    // characters for some dumb reason
#ifdef __WIN32__
    VALUE env = rb_const_get(rb_mKernel, rb_intern("ENV"));
    return rb_funcall(env, rb_intern("[]"), 1, rb_str_new_cstr("USERNAME"));
#else
    return rb_utf8_str_new_cstr(mkxp_sys::getUserName().c_str());
#endif
}

RB_METHOD(mkxpGameTitle) {
    RB_UNUSED_PARAM;
    
    return rb_utf8_str_new_cstr(shState->config().game.title.c_str());
}

RB_METHOD(mkxpPowerState) {
    RB_UNUSED_PARAM;
    
    int secs, pct;
    SDL_PowerState ps = SDL_GetPowerInfo(&secs, &pct);
    
    VALUE hash = rb_hash_new();
    
    rb_hash_aset(hash, ID2SYM(rb_intern("seconds")),
                 (secs > -1) ? INT2NUM(secs) : RUBY_Qnil);
    
    rb_hash_aset(hash, ID2SYM(rb_intern("percent")),
                 (pct > -1) ? INT2NUM(pct) : RUBY_Qnil);
    
    rb_hash_aset(hash, ID2SYM(rb_intern("discharging")),
                 rb_bool_new(ps == SDL_POWERSTATE_ON_BATTERY));
    
    return hash;
}

RB_METHOD(mkxpSettingsMenu) {
    RB_UNUSED_PARAM;
    
    shState->eThread().requestSettingsMenu();
    
    return Qnil;
}

RB_METHOD(mkxpCpuCount) {
    RB_UNUSED_PARAM;
    
    return INT2NUM(SDL_GetCPUCount());
}

RB_METHOD(mkxpSystemMemory) {
    RB_UNUSED_PARAM;
    
    return INT2NUM(SDL_GetSystemRAM());
}

RB_METHOD_GUARD(mkxpReloadPathCache) {
    RB_UNUSED_PARAM;
    
    shState->fileSystem().reloadPathCache();
    return Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD_GUARD(mkxpAddPath) {
    RB_UNUSED_PARAM;
    
    VALUE path, mountpoint, reload;
    rb_scan_args(argc, argv, "12", &path, &mountpoint, &reload);
    SafeStringValue(path);
    if (mountpoint != Qnil) SafeStringValue(mountpoint);
    
    const char *mp = (mountpoint == Qnil) ? 0 : RSTRING_PTR(mountpoint);
    
    /* Runa: default reload to false -- see patch #35 in build-mkxpz.sh.
     * A script that explicitly passes reload=true is unaffected; this
     * only avoids an unnecessary full VFS re-walk for a caller that
     * omitted the argument entirely. */
    bool rl = false;
    if (reload != Qnil)
        rb_bool_arg(reload, &rl);
    
    shState->fileSystem().addPath(RSTRING_PTR(path), mp, rl);
    
    return path;
}
RB_METHOD_GUARD_END

RB_METHOD_GUARD(mkxpRemovePath) {
    RB_UNUSED_PARAM;
    
    VALUE path, reload;
    rb_scan_args(argc, argv, "11", &path, &reload);
    SafeStringValue(path);
    
    bool rl = true;
    if (reload != Qnil)
        rb_bool_arg(reload, &rl);
    
    shState->fileSystem().removePath(RSTRING_PTR(path), rl);
    
    return path;
}
RB_METHOD_GUARD_END

RB_METHOD(mkxpFileExists) {
    RB_UNUSED_PARAM;
    
    VALUE path;
    rb_scan_args(argc, argv, "1", &path);
    SafeStringValue(path);
    
    if (shState->fileSystem().exists(RSTRING_PTR(path)))
        return Qtrue;
    return Qfalse;
}

RB_METHOD(mkxpSetDefaultFontFamily) {
    RB_UNUSED_PARAM;
    
    VALUE familyV;
    rb_scan_args(argc, argv, "1", &familyV);
    SafeStringValue(familyV);
    
    std::string family(RSTRING_PTR(familyV));
    shState->fontState().setDefaultFontFamily(family);
    
    return Qnil;
}

RB_METHOD_GUARD(mkxpStringToUTF8) {
    RB_UNUSED_PARAM;
    
    rb_check_argc(argc, 0);
    
    std::string ret(RSTRING_PTR(self), RSTRING_LEN(self));
    ret = Encoding::convertString(ret);
    
    return rb_utf8_str_new(ret.c_str(), ret.length());
}
RB_METHOD_GUARD_END

RB_METHOD_GUARD(mkxpStringToUTF8Bang) {
    RB_UNUSED_PARAM;
    
    rb_check_argc(argc, 0);
    
    std::string ret(RSTRING_PTR(self), RSTRING_LEN(self));
    ret = Encoding::convertString(ret);
    
    rb_str_resize(self, ret.length());
    memcpy(RSTRING_PTR(self), ret.c_str(), RSTRING_LEN(self));
    
#if RAPI_FULL >= 190
    rb_funcall(self, rb_intern("force_encoding"), 1, rb_enc_from_encoding(rb_utf8_encoding()));
#endif
    
    return self;
}
RB_METHOD_GUARD_END

#ifdef __APPLE__
#define OPENCMD "open "
#define OPENARGS "--args"
#elif defined(__linux__)
#define OPENCMD "xdg-open "
#define OPENARGS ""
#else
#define OPENCMD "start /b \"launch\" "
#define OPENARGS ""
#endif

RB_METHOD_GUARD(mkxpLaunch) {
    RB_UNUSED_PARAM;
    
    VALUE cmdname, args;
    
    rb_scan_args(argc, argv, "11", &cmdname, &args);
    SafeStringValue(cmdname);
    
    std::string command(OPENCMD);
    command += "\""; command += RSTRING_PTR(cmdname); command += "\"";
    
    if (args != RUBY_Qnil) {
#ifndef __linux__
        command += " ";
        command += OPENARGS;
        Check_Type(args, T_ARRAY);
        
        for (int i = 0; i < RARRAY_LEN(args); i++) {
            VALUE arg = rb_ary_entry(args, i);
            SafeStringValue(arg);
            
            if (RSTRING_LEN(arg) <= 0)
                continue;
            
            command += " ";
            command += RSTRING_PTR(arg);
        }
#else
        Debug() << command << ":" << "Arguments are not supported with xdg-open. Ignoring.";
#endif
    }
    
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
#if TARGET_OS_IPHONE
    throw Exception(Exception::MKXPError, "Launch is not supported on iOS");
#else
    if (std::system(command.c_str()) != 0) {
        throw Exception(Exception::MKXPError, "Failed to launch \"%s\"", RSTRING_PTR(cmdname));
    }
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
#endif
    
    return RUBY_Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD_GUARD(mkxpParseCSV) {
    RB_UNUSED_PARAM;
    
    VALUE str;
    rb_scan_args(argc, argv, "1", &str);
    SafeStringValue(str);
    
    VALUE ret = rb_ary_new();
    std::stringstream stream(RSTRING_PTR(str));
    try {
        rapidcsv::Document doc(stream, rapidcsv::LabelParams(-1,-1), rapidcsv::SeparatorParams(',', false, true, true, true));
        for (int r = 0; r < doc.GetRowCount(); r++) {
            VALUE col = rb_ary_new();
            for (int c = 0; c < doc.GetColumnCount(); c++) {
                std::string str = doc.GetCell<std::string>(c, r);
                rb_ary_push(col, rb_utf8_str_new(str.c_str(), str.length()));
            }
            rb_ary_push(ret, col);
        }
    } catch (std::exception &e) {
        throw Exception(Exception::MKXPError, "Failed to parse CSV: %s", e.what());
    }

    return ret;
}
RB_METHOD_GUARD_END

json5pp::value loadUserSettings() {
    json5pp::value ret;
    VALUE cpath = rb_utf8_str_new_cstr(shState->config().userConfPath.c_str());
    
    if (rb_funcall(rb_cFile, rb_intern("exists?"), 1, cpath) == Qtrue) {
        VALUE f = rb_funcall(rb_cFile, rb_intern("open"), 2, cpath, rb_str_new("r", 1));
        VALUE data = rb_funcall(f, rb_intern("read"), 0);
        rb_funcall(f, rb_intern("close"), 0);
        ret = json5pp::parse5(RSTRING_PTR(data));
    }
    
    if (!ret.is_object())
        ret = json5pp::object({});
    
    return ret;
}

void saveUserSettings(json5pp::value &settings) {
    VALUE cpath = rb_utf8_str_new_cstr(shState->config().userConfPath.c_str());
    VALUE f = rb_funcall(rb_cFile, rb_intern("open"), 2, cpath, rb_str_new("w", 1));
    rb_funcall(f, rb_intern("write"), 1, rb_utf8_str_new_cstr(settings.stringify5(json5pp::rule::space_indent<>()).c_str()));
    rb_funcall(f, rb_intern("close"), 0);
}

RB_METHOD(mkxpGetJSONSetting) {
    RB_UNUSED_PARAM;
    
    VALUE sname;
    rb_scan_args(argc, argv, "1", &sname);
    SafeStringValue(sname);
    
    auto settings = loadUserSettings();
    auto &s = settings.as_object();
    
    if (s[RSTRING_PTR(sname)].is_null()) {
        return json2rb(shState->config().raw.as_object()[RSTRING_PTR(sname)]);
    }
    
    return json2rb(s[RSTRING_PTR(sname)]);
    
}

RB_METHOD_GUARD(mkxpSetJSONSetting) {
    RB_UNUSED_PARAM;
    
    VALUE sname, svalue;
    rb_scan_args(argc, argv, "2", &sname, &svalue);
    SafeStringValue(sname);
    
    auto settings = loadUserSettings();
    auto &s = settings.as_object();
    s[RSTRING_PTR(sname)] = rb2json(svalue);
    saveUserSettings(settings);
    
    return Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD(mkxpGetAllJSONSettings) {
    RB_UNUSED_PARAM;
    
    return json2rb(shState->config().raw);
}

static VALUE rgssMainCb(VALUE block) {
    rb_funcall2(block, rb_intern("call"), 0, 0);
    return Qnil;
}

static VALUE rgssMainRescue(VALUE arg, VALUE exc) {
    VALUE *excRet = (VALUE *)arg;
    
    *excRet = exc;
    
    return Qnil;
}

static bool processReset(bool rubyExc) {
	const char *str = "Audio.__reset__; Graphics.__reset__;";
	
	if (rubyExc) {
		rb_eval_string(str);
	} else {
		int state;
		rb_eval_string_protect(str, &state);
		return state;
	}
	
	return 0;
}

#if RAPI_FULL > 187
static VALUE newStringUTF8(const char *string, long length) {
    return rb_enc_str_new(string, length, rb_utf8_encoding());
}
#else
#define newStringUTF8 rb_str_new
#endif

struct evalArg {
    VALUE string;
    VALUE filename;
    /* Runa patch #73: true only for the game's own RGSS script sections. */
    bool gated;
};

/* Runa patch #73 (RUNA-590) -- an RGSS1 top-level `@ivar = v` raises.
 *
 * `topSelf` above is `Qnil` for rgssVersion 1, so every RGSS1 script section
 * is evaluated with `self == nil`.  Ruby 1.8.1 (what RGSS1 actually ships)
 * let you store instance variables on `nil`; Ruby 3.1.3 freezes it.  So any
 * top-level ivar write -- including one inside a top-level `def` invoked from
 * a top-level `proc`, which is the Essentials HiddenMoveHandlers/EventHandlers
 * idiom -- dies with `FrozenError: can't modify frozen NilClass: nil`.
 * Measured: one game's Fly (`Klein Fly Animation:45`, `@initialy =`),
 * and 310 such sites across 16 of the 22 XP games in the test library.
 *
 * Evaluating with the real top self instead fixes all of them, but it is NOT
 * safe to do unconditionally: a section that *observes* `self` would see a
 * different value.  That is not hypothetical -- the Chinese fangame Xin Ji Yuan Ying Ci's
 * `BattleHandlers_Abilities` passes `self` as the `move` argument of
 * `pbCanConfuse?(user, showMessages, move = nil, ...)`, whose body does
 * `!(move && move.ignoresSubstitute?(user))`.  With `nil` the guard
 * short-circuits; with `main` it calls `main.ignoresSubstitute?` and raises,
 * whenever the target has a Substitute up.  Two abilities in a shipped game.
 *
 * So the receiver is chosen PER SECTION, and only where the choice cannot be
 * observed: if the section's source never contains the bare token `self`, no
 * expression in it can reference the receiver, so swapping it is invisible.
 * The test is deliberately lexical and deliberately over-inclusive -- `self`
 * in a comment or a string, or inside a `class` body, all count as a mention
 * and keep the legacy `nil`.  False positives cost a section the fix; there
 * are no false negatives, which is the direction that matters.
 *
 * Cross-section ivar sharing cannot be broken by mixing receivers: for a game
 * that works today, no top-level ivar write can ever have SUCCEEDED (it would
 * have raised), so nothing load-bearing can depend on where those ivars live.
 *
 * Measured over the same 22 games: 194 of the 310 sites get the real self,
 * 116 keep `nil`.  That game's `Klein Fly Animation` is self-free, so Fly is
 * fixed; the Chinese fangame Xin Ji Yuan Ying Ci's `BattleHandlers_Abilities` mentions `self`, so it is
 * declined and cannot regress.
 *
 * `Config::rgss1TopSelf` overrides the whole thing without a rebuild:
 * 0 pins the upstream `nil`, 1 pins the real top self, -1 (default) is the
 * per-section gate above. */
static bool runaBareToken(const char *s, long len, const char *tok, long tlen) {
    if (!s || len < tlen)
        return false;
    for (long i = 0; i + tlen <= len; ++i) {
        if (s[i] != tok[0] || memcmp(s + i, tok, (size_t)tlen) != 0)
            continue;
        /* Byte-wise identifier test, not isalnum(): the locale is irrelevant
         * here and a byte >= 0x80 (a UTF-8 lead/continuation byte in a CJK
         * game's source) must count as a boundary, i.e. as a match. */
        unsigned char p = (i > 0)             ? (unsigned char)s[i - 1]    : 0;
        unsigned char n = (i + tlen < len)    ? (unsigned char)s[i + tlen] : 0;
        bool pIdent = (p == '_') || (p >= '0' && p <= '9') ||
                      (p >= 'A' && p <= 'Z') || (p >= 'a' && p <= 'z');
        bool nIdent = (n == '_') || (n >= '0' && n <= '9') ||
                      (n >= 'A' && n <= 'Z') || (n >= 'a' && n <= 'z');
        if (!pIdent && !nIdent)
            return true;
    }
    return false;
}

/* Could evaluating this section with a different receiver be OBSERVED?
 * Two lexical reasons, and the second one is not optional:
 *
 *   `self` -- the section can name the receiver directly, pass it as an
 *             argument, or call a method on it.
 *
 *   `eval` -- Kernel#eval with no binding argument inherits the CURRENT
 *             self, so such a section can run code this test never saw.
 *             Not hypothetical: one game's ENTIRE script body is reached from a
 *             114-byte section that reads
 *             `eval(File.read("Scripts/<Game>/Bootstrap.rb"))`, and
 *             several other large games
 *             are the same shape -- together 750k+ lines of loose .rb that no
 *             census of Scripts.rxdata can inspect. Without this clause the
 *             gate would silently re-home the receiver for the whole of the
 *             two most-played games in the library.
 *             `instance_eval`/`class_eval`/`module_eval` are deliberately NOT
 *             matched (the leading `_` is an identifier byte) and need no
 *             match: they rebind self themselves, explicitly.
 *
 * Also note what is NOT needed here: an implicit-receiver call such as `nil?`
 * or `instance_variable_get` observes self without writing either token. That
 * hole is real, and it is closed by measurement rather than by the gate --
 * audited across all 2,615 sections the gate enables in the local library, 3
 * flags, all three false positives. Re-run that audit before
 * widening anything here.
 *
 * The `eval` clause is free: over the same library it declines 0 of the 194
 * sites the `self` clause repairs. */
static bool runaSectionObservesSelf(const char *s, long len) {
    return runaBareToken(s, len, "self", 4) || runaBareToken(s, len, "eval", 4);
}

static VALUE runaEvalSelf(VALUE string, bool gated) {
    /* Runa's own preload and any mkxp.json preloadScript/postloadScript are
     * NOT gated, deliberately.  They reach here through runCustomScript, they
     * were written against the nil `self` this engine has always given them,
     * and they gain nothing from the repair -- Runa's preload sets no
     * top-level ivars.
     *
     * Measured: Runa's 14,411-line preload mentions `self` 300+ times (every
     * `def self.foo` in RUNA_DIAG), and one game's `runa_probe.rb` 4 times,
     * so the gate would in fact decline all of them today.  This flag is
     * therefore belt-and-braces rather than load-bearing -- and it stays,
     * because "our compat layer keeps its receiver" should be an invariant we
     * state, not an accident of the preload happening to contain the token.
     * A future self-free preloadScript must not silently change meaning. */
    if (!gated)
        return topSelf;
    /* RGSS2/RGSS3 already evaluate with the real top self -- never touched. */
    if (!NIL_P(topSelf))
        return topSelf;
    /* Before mriBindingExecute has run, or if anything is unexpected, behave
     * exactly as upstream. */
    if (NIL_P(runaRealTopSelf))
        return topSelf;

    int mode = shState ? shState->config().rgss1TopSelf : 0;
    if (mode == 0) {
        ++runaTopSelfLegacy;
        return topSelf;
    }
    if (mode != 1 &&
        runaSectionObservesSelf(RSTRING_PTR(string), RSTRING_LEN(string))) {
        ++runaTopSelfLegacy;
        return topSelf;
    }
    ++runaTopSelfFixed;
    return runaRealTopSelf;
}

static VALUE evalHelper(evalArg *arg) {
    VALUE argv[] = {arg->string, Qnil, arg->filename};
    return rb_funcall2(runaEvalSelf(arg->string, arg->gated), rb_intern("eval"),
                       ARRAY_SIZE(argv), argv);
}

static VALUE evalString(VALUE string, VALUE filename, int *state,
                        bool gated = false) {
    evalArg arg = {string, filename, gated};
    return rb_protect((VALUE(*)(VALUE))evalHelper, (VALUE)&arg, state);
}

static void runCustomScript(const std::string &filename) {
    std::string scriptData;
    
    if (!readFileSDL(filename.c_str(), scriptData)) {
        showMsg(std::string("Unable to open '") + filename + "'");
        return;
    }
    
    evalString(newStringUTF8(scriptData.c_str(), scriptData.size()),
               newStringUTF8(filename.c_str(), filename.size()), NULL);
}

RB_METHOD_GUARD(mriRgssMain) {
    RB_UNUSED_PARAM;

    /* Execute postload scripts */
    const Config &conf = shState->rtData().config;
    for (std::vector<std::string>::const_iterator i = conf.postloadScripts.begin();
        i != conf.postloadScripts.end(); ++i)
    {
        if (shState->rtData().rqTerm)
            break;
        runCustomScript(*i);
    }

    while (true) {
        VALUE exc = Qnil;
#if RAPI_FULL < 270
        rb_rescue2((VALUE(*)(ANYARGS))rgssMainCb, rb_block_proc(),
                   (VALUE(*)(ANYARGS))rgssMainRescue, (VALUE)&exc, rb_eException,
                   (VALUE)0);
#else
        rb_rescue2(rgssMainCb, rb_block_proc(), rgssMainRescue, (VALUE)&exc,
                   rb_eException, (VALUE)0);
#endif
        
        if (NIL_P(exc))
            break;
        
        if (rb_obj_class(exc) == getRbData()->exc[Reset])
            processReset(true);
        else
            rb_exc_raise(exc);
    }
    
    return Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD_GUARD(mriRgssStop) {
    RB_UNUSED_PARAM;
    
    while (true)
        shState->graphics().update();
    
    return Qnil;
}
RB_METHOD_GUARD_END

RB_METHOD(_kernelCaller) {
    RB_UNUSED_PARAM;
    
    VALUE trace =
    rb_funcall2(rb_mKernel, rb_intern("_mkxp_kernel_caller_alias"), 0, 0);
    
    if (!RB_TYPE_P(trace, RUBY_T_ARRAY))
        return trace;
    
    long len = RARRAY_LEN(trace);
    
    if (len < 2)
        return trace;
    
    /* Remove useless "ruby:1:in 'eval'" */
    rb_ary_pop(trace);
    
    /* Also remove trace of this helper function */
    rb_ary_shift(trace);
    
    len -= 2;
    
    if (len == 0)
        return trace;
    
    /* RMXP does this, not sure if specific or 1.8 related */
    VALUE args[] = {rb_utf8_str_new_cstr(":in `<main>'"), rb_utf8_str_new_cstr("")};
    rb_funcall2(rb_ary_entry(trace, len - 1), rb_intern("gsub!"), 2, args);
    
    return trace;
}

VALUE kernelLoadDataInt(const char *filename, bool rubyExc, bool raw);

struct BacktraceData {
    /* Maps: Ruby visible filename, To: Actual script name */
    BoostHash<std::string, std::string> scriptNames;
};

/* Runa: forward decl so runRMXPScripts (defined above showExc in this
 * file) can call it when skipping a failing script -- see patch #12
 * in build-mkxpz.sh. */
static void showExc(VALUE exc, const BacktraceData &btData, bool interactive = true);

bool evalScript(VALUE string, const char *filename)
{
    int state;
    evalString(string, rb_utf8_str_new_cstr(filename), &state);
    if (state) return false;
    return true;
}


#define SCRIPT_SECTION_FMT (rgssVer >= 3 ? "{%04ld}" : "Section%03ld")

static void runRMXPScripts(BacktraceData &btData) {
    const Config &conf = shState->rtData().config;
    const std::string &scriptPack = conf.game.scripts;
    
    if (scriptPack.empty()) {
        showMsg("No script file has been specified. Check the game's INI and try again.");
        return;
    }
    
    if (!shState->fileSystem().exists(scriptPack.c_str())) {
        showMsg("Unable to load scripts from '" + scriptPack + "'");
        return;
    }
    
    VALUE scriptArray;
    
    /* We checked if Scripts.rxdata exists, but something might
     * still go wrong */
    try {
        scriptArray = kernelLoadDataInt(scriptPack.c_str(), false, false);
    } catch (const Exception &e) {
        showMsg(std::string("Failed to read script data: ") + e.msg);
        return;
    }
    
    if (!RB_TYPE_P(scriptArray, RUBY_T_ARRAY)) {
        showMsg("Failed to read script data");
        return;
    }
    
    rb_gv_set("$RGSS_SCRIPTS", scriptArray);
    
    long scriptCount = RARRAY_LEN(scriptArray);
    
    std::string decodeBuffer;
    decodeBuffer.resize(0x1000);
    
    for (long i = 0; i < scriptCount; ++i) {
        VALUE script = rb_ary_entry(scriptArray, i);
        
        if (!RB_TYPE_P(script, RUBY_T_ARRAY))
            continue;
        
        VALUE scriptName = rb_ary_entry(script, 1);
        VALUE scriptString = rb_ary_entry(script, 2);
        
        int result = Z_OK;
        unsigned long bufferLen;
        
        while (true) {
            unsigned char *bufferPtr = reinterpret_cast<unsigned char *>(
                                                                         const_cast<char *>(decodeBuffer.c_str()));
            const unsigned char *sourcePtr =
            reinterpret_cast<const unsigned char *>(RSTRING_PTR(scriptString));
            
            bufferLen = decodeBuffer.length();
            
            result = uncompress(bufferPtr, &bufferLen, sourcePtr,
                                RSTRING_LEN(scriptString));
            
            bufferPtr[bufferLen] = '\0';
            
            if (result != Z_BUF_ERROR)
                break;
            
            decodeBuffer.resize(decodeBuffer.size() * 2);
        }
        
        if (result != Z_OK) {
            static char buffer[256];
            snprintf(buffer, sizeof(buffer), "Error decoding script %ld: '%s'", i,
                     RSTRING_PTR(scriptName));
            
            showMsg(buffer);
            
            break;
        }
        
        rb_ary_store(script, 3, rb_utf8_str_new_cstr(decodeBuffer.c_str()));
    }
    
    /* Execute preloaded scripts */
    for (std::vector<std::string>::const_iterator i = conf.preloadScripts.begin();
         i != conf.preloadScripts.end(); ++i)
    {
        if (shState->rtData().rqTerm)
            break;
        runCustomScript(*i);
    }
    
    VALUE exc = rb_gv_get("$!");
    if (exc != Qnil)
        return;

    /* Runa patch #74: say up front whether the blend-blt path reads the
     * destination in place (GL_EXT_shader_framebuffer_fetch) or copies it.
     * ext=0 means the context has no extension; usable=0 with ext=1 means
     * debug switch H forced the copy path. Read this before theorising
     * about a blt-bound stall -- the two paths differ 15x per call. */
    {
        int st = runa_blt_fetch_state();
        char runaT74[160];
        snprintf(runaT74, sizeof(runaT74),
                 "RUNA_DIAG.miss(:platform, 'blt_fbfetch', "
                 "'ext=%d usable=%d (patch #74)') if defined?(RUNA_DIAG)\n",
                 (st >> 1) & 1, st & 1);
        int stateT74;
        rb_eval_string_protect(runaT74, &stateT74);
        if (stateT74) rb_set_errinfo(Qnil);
    }
    
    while (true) {
        for (long i = 0; i < scriptCount; ++i) {
            if (shState->rtData().rqTerm)
                break;
            
            VALUE script = rb_ary_entry(scriptArray, i);
            VALUE scriptDecoded = rb_ary_entry(script, 3);
            VALUE string =
            newStringUTF8(RSTRING_PTR(scriptDecoded), RSTRING_LEN(scriptDecoded));
            
            VALUE fname;
            const char *scriptName = RSTRING_PTR(rb_ary_entry(script, 1));
            char buf[512];
            int len;
            
            if (conf.useScriptNames)
                len = snprintf(buf, sizeof(buf), "%03ld:%s", i, scriptName);
            else
                len = snprintf(buf, sizeof(buf), SCRIPT_SECTION_FMT, i);
            
            fname = newStringUTF8(buf, len);
            btData.scriptNames.insert(buf, scriptName);
            
            
            // if the script name starts with |s|, only execute
            // it if "s" is the same first letter as the platform
            // we're running on
            
            // |W| - Windows, |M| - Mac OS X, |L| - Linux
            
            // Adding a 'not' symbol means it WON'T run on that
            // platform (i.e. |!W| won't run on Windows)
            /*
             if (scriptName[0] == '|') {
             int len = strlen(scriptName);
             if (len > 2) {
             if (scriptName[1] == '!' && len > 3 &&
             scriptName[3] == scriptName[0]) {
             if (toupper(scriptName[2]) == platform[0])
             continue;
             }
             if (scriptName[2] == scriptName[0] &&
             toupper(scriptName[1]) != platform[0])
             continue;
             }
             }
             */
            
            int state;
            
            evalString(string, fname, &state, /* gated (patch #73) */ true);
            if (state)
            {
                /* Runa: retry a script's eval with its source re-tagged as
                 * ASCII-8BIT (binary) if the failure is specifically a
                 * SyntaxError -- see patch #20 in build-mkxpz.sh for why.
                 * Does not touch the engine's global default encoding
                 * (still UTF-8) -- only this one script's source, and only
                 * as a fallback attempt after UTF-8 has already failed. */
                VALUE runaRetryExcClass = rb_obj_class(rb_errinfo());
                if (runaRetryExcClass == rb_eSyntaxError) {
                    VALUE runaBinString = rb_str_dup(string);
                    rb_funcall(runaBinString, rb_intern("force_encoding"), 1,
                               rb_enc_from_encoding(rb_ascii8bit_encoding()));
                    rb_set_errinfo(Qnil);
                    evalString(runaBinString, fname, &state, /* gated (patch #73) */ true);

                    /* Runa: patch #21 -- if the ASCII-8BIT retry ALSO
                     * fails with a SyntaxError specifically saying
                     * "Invalid retry", replace just that one line's
                     * bare `retry` with `redo` and try once more. See
                     * patch #21 in build-mkxpz.sh for the full
                     * reasoning and verification. */
                    if (state) {
                        VALUE runaExcClass2 = rb_obj_class(rb_errinfo());
                        if (runaExcClass2 == rb_eSyntaxError) {
                            VALUE runaExcMsg2 = rb_funcall2(rb_errinfo(), rb_intern("message"), 0, NULL);
                            VALUE runaLineRe = rb_funcall(rb_cRegexp, rb_intern("new"), 1,
                                rb_str_new_cstr(":(\\d+):\\s*Invalid retry"));
                            VALUE runaLineMatch = rb_funcall(runaExcMsg2, rb_intern("match"), 1, runaLineRe);
                            if (!NIL_P(runaLineMatch)) {
                                VALUE runaLineStr = rb_funcall(runaLineMatch, rb_intern("[]"), 1, INT2FIX(1));
                                long runaLineNo = NUM2LONG(rb_funcall(runaLineStr, rb_intern("to_i"), 0));
                                VALUE runaLines = rb_funcall(runaBinString, rb_intern("split"), 2,
                                    rb_str_new_cstr("\n"), INT2FIX(-1));
                                long runaIdx = runaLineNo - 1;
                                if (runaIdx >= 0 && runaIdx < RARRAY_LEN(runaLines)) {
                                    VALUE runaLine = rb_ary_entry(runaLines, runaIdx);
                                    VALUE runaRetryRe = rb_funcall(rb_cRegexp, rb_intern("new"), 1,
                                        rb_str_new_cstr("\\bretry\\b"));
                                    VALUE runaFixedLine = rb_funcall(runaLine, rb_intern("sub"), 2,
                                        runaRetryRe, rb_str_new_cstr("redo"));
                                    if (rb_str_cmp(runaLine, runaFixedLine) != 0) {
                                        rb_ary_store(runaLines, runaIdx, runaFixedLine);
                                        VALUE runaFixedSrc = rb_funcall(runaLines, rb_intern("join"), 1,
                                            rb_str_new_cstr("\n"));
                                        rb_set_errinfo(Qnil);
                                        evalString(runaFixedSrc, fname, &state, /* gated (patch #73) */ true);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (state)
            {
                /* Runa: don't let one broken script (e.g. an optional
                 * community patch/bonus script) abort loading of every
                 * OTHER script in the game. Reset exceptions (the
                 * engine's own title/new-game restart mechanism) still
                 * propagate exactly as before via the outer while(true)
                 * loop below -- only a genuine uncaught error gets shown
                 * (same dialog as always) and skipped past. */
                VALUE skippedExc = rb_errinfo();
                if (rb_obj_class(skippedExc) == getRbData()->exc[Reset])
                    break;
                if (!NIL_P(skippedExc)) {
                    /* Runa: raw script-exception logger -- see patch #15
                     * in build-mkxpz.sh for why this exists alongside
                     * showExc()'s own RUNA_DIAG call. Includes a RAW
                     * (unparsed) backtrace -- unlike showExc()'s own
                     * file/line extraction, this can't be defeated by a
                     * malformed backtrace, and pinpoints the exact call
                     * site for exceptions like ArgumentError that aren't
                     * explained by the class/message alone. */
                    if (rb_const_defined(rb_cObject, rb_intern("RUNA_DIAG"))) {
                        VALUE excClass = rb_class_path(rb_obj_class(skippedExc));
                        VALUE excMsg = rb_funcall2(skippedExc, rb_intern("message"), 0, NULL);
                        VALUE excBt = rb_funcall2(skippedExc, rb_intern("backtrace"), 0, NULL);
                        VALUE btJoined = RB_TYPE_P(excBt, RUBY_T_ARRAY)
                            ? rb_ary_join(rb_ary_subseq(excBt, 0, 6), rb_str_new_cstr(" | "))
                            : rb_str_new_cstr("(no backtrace)");
                        VALUE runaDiag = rb_const_get(rb_cObject, rb_intern("RUNA_DIAG"));
                        rb_funcall(runaDiag, rb_intern("miss"), 4,
                                   ID2SYM(rb_intern("raw_script_exc")),
                                   excClass, excMsg, btJoined);
                    }
                    showExc(skippedExc, btData, false);
                }
                rb_set_errinfo(Qnil);
                continue;
            }

            /* Runa: Moghunter's widely-reused "Animated Title A" script
             * (module MOG_SCENE_TITLE_A) ships with a stray extra `end`
             * that closes `class Scene_Title` one method early (confirmed
             * via standalone Ruby harness against the real decompressed
             * script source, "Grounded v1.1" -- the class body ends right
             * after `def update`, so every method from
             * `update_multiple_layers` through `execute_random_picture`
             * lands on Object instead of Scene_Title). Those methods still
             * run fine (Ruby dispatches them via Object's ancestry), but
             * bare references to the module's own constants (e.g.
             * RANDOM_PICTURES_DURATION) raise NameError, because constant
             * lookup uses the method's lexical scope (top-level Object,
             * which was never `include`d) rather than the calling
             * instance's class. This is a bug in the game's own bundled
             * script -- it would crash identically on real RPG Maker VX
             * Ace -- but since this exact script is copy-pasted across
             * many VX Ace games, also include the module into Object so
             * those stray top-level methods can still resolve its
             * constants. MUST run here, immediately after each script
             * loads successfully, NOT in the post-loop "late-bound compat
             * gaps" block below -- "Main" (the script that actually calls
             * SceneManager.run() and therefore the Title screen) is always
             * the LAST script in the pack, so a fix placed after this
             * whole loop only takes effect after Main has already run (and
             * potentially already crashed) once. Confirmed on-device via
             * runa_compat.log: the original post-loop placement logged
             * CONST_SCOPE AFTER the NameError had already fired, i.e. one
             * session too late. See patch #51 in build-mkxpz.sh for why. */
            {
                int lateState2;
                rb_eval_string_protect(
                    "if defined?(MOG_SCENE_TITLE_A) && !Object.ancestors.include?(MOG_SCENE_TITLE_A)\n"
                    "  Object.send(:include, MOG_SCENE_TITLE_A)\n"
                    "  RUNA_DIAG.miss(:const_scope, 'MOG_SCENE_TITLE_A', 'Object') if defined?(RUNA_DIAG)\n"
                    "end\n",
                    &lateState2);
                if (lateState2) rb_set_errinfo(Qnil);
            }
        }

        /* Runa patch #73 (RUNA-590): say which receiver the sections got.
         * Without this line a log cannot tell "the per-section gate ran and
         * declined everything" from "the gate never ran at all" -- the exact
         * silent-failure shape RUNA-528/532 cost three builds to learn.
         * RGSS1 only; for RGSS2/3 both counters are 0 and the line is noise. */
        if (rgssVer == 1) {
            char runaT73[192];
            snprintf(runaT73, sizeof(runaT73),
                     "RUNA_DIAG.miss(:platform, 'RGSS1_topSelf', "
                     "'real_self=%lu nil_self=%lu (patch #73)') if defined?(RUNA_DIAG)\n",
                     runaTopSelfFixed, runaTopSelfLegacy);
            int stateT73;
            rb_eval_string_protect(runaT73, &stateT73);
            if (stateT73) rb_set_errinfo(Qnil);
        }

        /* Runa patch #74: how many tainted blts took each path this session.
         * fetch>0 proves the shader compiled and was used; copy>0 alongside
         * ext=1 usable=1 means KGL_SUBTRACT blts (the only NORMAL-mode
         * exception) or the shader failed after the PLATFORM line printed. */
        {
            char runaT74b[192];
            snprintf(runaT74b, sizeof(runaT74b),
                     "RUNA_DIAG.miss(:platform, 'blt_fbfetch_calls', "
                     "'fetch=%lu copy=%lu failed=%d (patch #74)') if defined?(RUNA_DIAG)\n",
                     runa_blt_fetch_calls, runa_blt_copy_calls, runa_blt_fetch_failed);
            int stateT74b;
            rb_eval_string_protect(runaT74b, &stateT74b);
            if (stateT74b) rb_set_errinfo(Qnil);
        }

        VALUE exc = rb_gv_get("$!");
        if (rb_obj_class(exc) != getRbData()->exc[Reset])
            break;
        
        if (processReset(false))
            break;
    }

    /* Runa: patch late-bound compat gaps that must wait until every one of
     * the game's OWN scripts has finished loading, so reopening a class
     * here can never race a real, later definition or risk a superclass
     * mismatch. See patch #14 in build-mkxpz.sh for why. */
    {
        int lateState;
        rb_eval_string_protect(
            "if defined?(Game_Interpreter) && !Game_Interpreter.method_defined?(:wait_for_message)\n"
            "  class Game_Interpreter\n"
            "    def wait_for_message\n"
            "    end\n"
            "  end\n"
            "  RUNA_DIAG.miss(:method, 'Game_Interpreter', 'wait_for_message') if defined?(RUNA_DIAG)\n"
            "end\n",
            &lateState);
        if (lateState) rb_set_errinfo(Qnil);
    }

}

static void showExc(VALUE exc, const BacktraceData &btData, bool interactive) {
    VALUE bt = rb_funcall2(exc, rb_intern("backtrace"), 0, NULL);
    VALUE msg = rb_funcall2(exc, rb_intern("message"), 0, NULL);
    VALUE bt0 = rb_ary_entry(bt, 0);
    VALUE name = rb_class_path(rb_obj_class(exc));
    
    VALUE ds = rb_sprintf("%" PRIsVALUE ": %" PRIsVALUE " (%" PRIsVALUE ")",
#if RAPI_MAJOR >= 2
                          bt0, exc, name);
#else
    // Ruby 1.9's version of this function needs char*
    RSTRING_PTR(bt0), RSTRING_PTR(exc), RSTRING_PTR(name));
#endif
    /* omit "useless" last entry (from ruby:1:in `eval') */
    for (long i = 1, btlen = RARRAY_LEN(bt) - 1; i < btlen; ++i)
        rb_str_catf(ds, "\n\tfrom %" PRIsVALUE,
#if RAPI_MAJOR >= 2
                    rb_ary_entry(bt, i));
#else
    RSTRING_PTR(rb_ary_entry(bt, i)));
#endif
    Debug() << StringValueCStr(ds);
    
    char *s = RSTRING_PTR(bt0);
    
    char line[16];
    std::string file(512, '\0');
    
    char *p = s + strlen(s);
    char *e;
    
    while (p != s)
        if (*--p == ':')
            break;
    
    e = p;
    
    while (p != s)
        if (*--p == ':')
            break;
    
    /* s         p  e
     * SectionXXX:YY: in 'blabla' */
    
    *e = '\0';
    strncpy(line, *p ? p + 1 : p, sizeof(line));
    line[sizeof(line) - 1] = '\0';
    *e = ':';
    e = p;
    
    /* s         e
     * SectionXXX:YY: in 'blabla' */
    
    *e = '\0';
    strncpy(&file[0], s, file.size());
    *e = ':';
    
    /* Shrink to fit */
    file.resize(strlen(file.c_str()));
    file = btData.scriptNames.value(file, file);
    
    std::string ms(640, '\0');
    snprintf(&ms[0], ms.size(), "Script '%s' line %s: %s occurred.\n\n%s",
             file.c_str(), line, RSTRING_PTR(name), RSTRING_PTR(msg));
    
    if (interactive) {
        showMsg(ms);
        return;
    }

    /* Runa: log-only disposition for recoverable script-load failures --
     * see patch #13 in build-mkxpz.sh for why. */
    if (rb_const_defined(rb_cObject, rb_intern("RUNA_DIAG"))) {
        VALUE runaDiag = rb_const_get(rb_cObject, rb_intern("RUNA_DIAG"));
        rb_funcall(runaDiag, rb_intern("miss"), 4,
                   ID2SYM(rb_intern("script_error")),
                   rb_str_new_cstr(file.c_str()),
                   name, msg);
    }
}

/* Runa: real zlib + digest extensions -- see patch #17 in build-mkxpz.sh
 * for why these are here instead of another Ruby-preload compat stub.
 * extern "C" linkage-specifications are only legal at namespace scope
 * (not inside a function body -- clang rejects both the brace and
 * single-declaration forms there with 'expected unqualified-id'), so
 * these must be declared here, not inside mriBindingExecute(). Their
 * real symbols are unmangled (zlib.c/digest.c/etc compiled as plain C,
 * -std=gnu99); without extern "C" this C++ translation unit would call
 * a mangled name that doesn't exist in libruby-static.a. */
extern "C" {
void Init_zlib(void);
void Init_digest(void);
void Init_md5(void);
void Init_sha1(void);
void Init_sha2(void);
/* Runa patch #86: ext/json, compiled by build-ruby.sh with Init_parser and
 * Init_generator renamed. ruby_init_ext is exported by load.c but is in no
 * public header. */
void Init_json_ext_parser(void);
void Init_json_ext_generator(void);
void ruby_init_ext(const char *name, void (*init)(void));
}

static void mriBindingExecute() {
    Config &conf = shState->rtData().config;

#if RAPI_MAJOR >= 2
    /* Normally only a ruby executable would do a sysinit,
     * but not doing it will lead to crashes due to closed
     * stdio streams on some platforms (eg. Windows) */
    int argc = 0;
    char **argv = 0;
    ruby_sysinit(&argc, &argv);

    RUBY_INIT_STACK;
    ruby_init();

    /* Runa: must run before ANY script (including Runa's own preload
     * compat layer) evaluates -- see the extern "C" block above
     * mriBindingExecute() and patch #17 in build-mkxpz.sh. rb_provide()
     * is required here: ext/digest/{md5,sha1,sha2}init.c each call the
     * inline rb_digest_namespace() (digest.h), which does
     * rb_require("digest") to make sure Digest is loaded first. Since
     * we called Init_digest() directly instead of going through Ruby's
     * normal extension-loading machinery, "digest" was never added to
     * $LOADED_FEATURES, so that rb_require searches the filesystem,
     * finds nothing, and raises LoadError -- so early in Ruby's boot
     * (right after ruby_init(), before any rescue/exception
     * infrastructure exists) that it aborts the whole process instead
     * of raising a catchable exception. rb_provide("digest") marks the
     * feature as already-loaded, matching what Ruby's own
     * ruby_init_ext()-style static-extension registration would have
     * done. Confirmed via two device crash reports on Build 154
     * (EXC_BAD_ACCESS/SIGABRT, Init_md5 -> rb_require -> raise_loaderror
     * -> rb_longjmp -> abort) affecting every native-engine game. */
    Init_digest();
    rb_provide("digest");
    Init_md5();
    Init_sha1();
    Init_sha2();
    Init_zlib();
    /* Runa patch #86: a game that bundles Ruby's own json.rb (one game
     * ships `Ruby Library 3.0.0/`) requires json/ext/parser and
     * json/ext/generator, which mkxp-z's Windows Ruby has built in. Registered,
     * not called: Init_* runs only on that require, so no `JSON` constant
     * exists before a game asks for one -- games that define their OWN JSON
     * (RUNA-756) must still find the name free. */
    ruby_init_ext("json/ext/parser.so", Init_json_ext_parser);
    ruby_init_ext("json/ext/generator.so", Init_json_ext_generator);

    std::vector<const char*> rubyArgsC{"mkxp-z"};
    rubyArgsC.push_back("-e ");
    void *node;
    if (conf.jit.enabled) {
#if RAPI_FULL >= 310
        // Ruby v3.1.0 renamed the --jit options to --mjit.
        std::string verboseLevel("--mjit-verbose=");
        std::string maxCache("--mjit-max-cache=");
        std::string minCalls("--mjit-min-calls=");
        rubyArgsC.push_back("--mjit");
#else
        std::string verboseLevel("--jit-verbose=");
        std::string maxCache("--jit-max-cache=");
        std::string minCalls("--jit-min-calls=");
        rubyArgsC.push_back("--jit");
#endif
        verboseLevel += std::to_string(conf.jit.verboseLevel);
        maxCache += std::to_string(conf.jit.maxCache);
        minCalls += std::to_string(conf.jit.minCalls);

        rubyArgsC.push_back(verboseLevel.c_str());
        rubyArgsC.push_back(maxCache.c_str());
        rubyArgsC.push_back(minCalls.c_str());
        node = ruby_options(rubyArgsC.size(), const_cast<char**>(rubyArgsC.data()));
    } else if (conf.yjit.enabled) {
        rubyArgsC.push_back("--yjit");
        // TODO: Maybe support --yjit-exec-mem-size, --yjit-call-threshold
        node = ruby_options(rubyArgsC.size(), const_cast<char**>(rubyArgsC.data()));
    } else {
        node = ruby_options(rubyArgsC.size(), const_cast<char**>(rubyArgsC.data()));
    }
    
    int state;
    bool valid = ruby_executable_node(node, &state);
    if (valid)
        state = ruby_exec_node(node);
    if (state || !valid) {
        // The message is formatted for and automatically spits
        // out to the terminal, so let's leave it that way for now
        /*
         VALUE exc = rb_errinfo();
         #if RAPI_FULL >= 250
         VALUE msg = rb_funcall(exc, rb_intern("full_message"), 0);
         #else
         VALUE msg = rb_funcall(exc, rb_intern("message"), 0);
         #endif
         */
        showMsg("An error occurred while initializing Ruby. (Invalid JIT settings?)");
        ruby_cleanup(state);
        shState->rtData().rqTermAck.set();
        return;
    }
    rb_enc_set_default_internal(rb_enc_from_encoding(rb_utf8_encoding()));
    rb_enc_set_default_external(rb_enc_from_encoding(rb_utf8_encoding()));
#else
    ruby_init();
    rb_eval_string("$KCODE='U'");
#ifdef __WIN32__
    if (!conf.winConsole) {
        VALUE iostr = rb_str_new2("NUL");
        // Sysinit isn't a thing yet, so send io to /dev/null instead
        rb_funcall(rb_gv_get("$stderr"), rb_intern("reopen"), 1, iostr);
        rb_funcall(rb_gv_get("$stdout"), rb_intern("reopen"), 1, iostr);
    }
#endif
#endif
    
    runaRealTopSelf = rb_eval_string("self");            /* Runa patch #73 */
    topSelf = rgssVer == 1 ? Qnil : runaRealTopSelf;
    
    VALUE rbArgv = rb_get_argv();
    for (const auto &str : conf.launchArgs)
        rb_ary_push(rbArgv, rb_utf8_str_new_cstr(str.c_str()));
    
    // Duplicates get pushed for some reason
    rb_funcall(rbArgv, rb_intern("uniq!"), 0);
    
    VALUE lpaths = rb_gv_get(":");
    rb_ary_clear(lpaths);
    
#if defined(MKXPZ_BUILD_XCODE) && RAPI_MAJOR >= 2
    std::string resPath = mkxp_fs::getResourcePath();
    resPath += "/Ruby/" + std::to_string(RAPI_MAJOR) + "." + std::to_string(RAPI_MINOR) + ".0";
    rb_ary_push(lpaths, rb_str_new(resPath.c_str(), resPath.size()));
#endif
    
    if (!conf.rubyLoadpaths.empty()) {
        /* Setup custom load paths */
        for (size_t i = 0; i < conf.rubyLoadpaths.size(); ++i) {
            std::string &path = conf.rubyLoadpaths[i];
            
            VALUE pathv = rb_str_new(path.c_str(), path.size());
            rb_ary_push(lpaths, pathv);
        }
    }
#ifndef WORKDIR_CURRENT
    else {
        rb_ary_push(lpaths, rb_utf8_str_new_cstr(mkxp_fs::getCurrentDirectory().c_str()));
    }
#endif
    
    RbData rbData;
    shState->setBindingData(&rbData);
    BacktraceData btData;
    
    mriBindingInit();
    
    std::string &customScript = conf.customScript;
    if (!customScript.empty())
        runCustomScript(customScript);
    else
        runRMXPScripts(btData);
    
#if RAPI_FULL > 187
    VALUE exc = rb_errinfo();
#else
    VALUE exc = rb_gv_get("$!");
#endif
    if (!NIL_P(exc) && !rb_obj_is_kind_of(exc, rb_eSystemExit))
        showExc(exc, btData);
    
    ruby_cleanup(0);
    
    shState->rtData().rqTermAck.set();
}

static void mriBindingTerminate() { throw Exception(Exception::SystemExit, " "); }

static void mriBindingReset() { throw Exception(Exception::Reset, " "); }
