#ifndef DRIVER2_H
#define DRIVER2_H

#include <types.h>
#include <libcd.h>
#include <libgte.h>
#include <libgpu.h>
#include <libspu.h>
#include <libmcrd.h>
#include <libmath.h>
#include <libetc.h>
#include <libapi.h>

#ifdef PSX
#include <inline_n.h>		// for Nugget PsyQ which doesn't use DMPSX
#else
#include <inline_c.h>
#endif

#include <gtemac.h>

#include <strings.h>
#include <rand.h>
#include <stdio.h>
#include <limits.h>

#include "platform.h"

#ifdef PSX
#define USE_PC_FILESYSTEM			0
#define USE_CRT_MALLOC				0
#else
#define USE_PC_FILESYSTEM			1   // PC filesystem is prioritized over CD
#define USE_CRT_MALLOC				0
#endif

#define USE_CD_FILESYSTEM			1	// use always
#define ENABLE_MISSION_FIXES		1
#define ENABLE_GAME_FIXES			1
#define ENABLE_GAME_ENCHANCEMENTS	1
#define ENABLE_BONUS_CONTENT		1

#if ENABLE_GAME_ENCHANCEMENTS
#define FEAT_TANNER_SAY_HEY_ON_ENTER_CAR
#define FEAT_TANNER_SAY_HEY_ON_EXIT_CAR
#define FEAT_SURVIVAL_CAR_SELECT
#define FEAT_SURVIVAL_COP_TWEAKS
#define FEAT_LOW_CPU_WAIT
#define FEAT_TIMER_TENTHS
#define FEAT_MINIMAP_NORTH_AT_EDGE
#define FEAT_FUEL
#define FEAT_REALISTIC_PHYSICS
#define FEAT_CINEMATIC_CAR_CAMERA
#ifndef PSX
#define FEAT_NAVIGATOR
#define FEAT_FAST_FULLSCREEN_MAP
#define FEAT_MODERN_MINIMAP
#define FEAT_DYNAMIC_WEATHER
#define FEAT_DAY_NIGHT_CYCLE
#define FEAT_SPEEDOMETER
#endif
#endif

// the sky and the light of the city change while playing
#if defined(FEAT_DYNAMIC_WEATHER) || defined(FEAT_DAY_NIGHT_CYCLE)
#define FEAT_CHANGING_SKY
#endif


#ifdef PSX
// TODO: Include PSX STUFF
#define trap(code)

#define printMsg					printf
#define printInfo					printf
#define printWarning				printf
#define printError					printf

#define LOAD_OVERLAY(filename, addr) Loadfile(filename, (char*)addr)

#else

#include <stdbool.h>
#include <stdio.h>

#define printMsg				PsyX_Log
#define printInfo				PsyX_Log_Info
#define printWarning			PsyX_Log_Warning
#define printError				PsyX_Log_Error

#ifdef __EMSCRIPTEN__
#define trap(ode) {printError("EXCEPTION code: %x\n", ode);}
#elif _MSC_VER >= 1400
#define trap(ode) {printError("EXCEPTION code: %x\n", ode); __debugbreak();}
#elif defined(__GNUC__)
#define trap(ode) {__asm__("int3");}
#else
#define trap(ode) {_asm int 0x03}
#endif

#define LOAD_OVERLAY(filename, addr) 1

#endif // PSX

#define D_CHECK_ERROR(expr, message) if(expr){ printError("%s - %s\n", FUNCNAME, message); while (FrameCnt != 0x78654321) trap(0x400); }

#include "reversing.h"

#include "version.h"
#include "dr2math.h"
#include "dr2limits.h"
#include "dr2types.h"
#include "dr2locale.h"

#endif // DRIVER2_H
