#include "driver2.h"

#if ENABLE_GAME_ENCHANCEMENTS

#include "features.h"
#include "system.h"
#include "mission.h"
#include "glaunch.h"
#include "main.h"
#include "pause.h"
#include "spool.h"
#include "xaplay.h"
#include "cutrecorder.h"
#include "camera.h"
#include "pedest.h"
#include "cop_ai.h"
#include "mdraw.h"
#include "overmap.h"
#include "../Frontend/FEmain.h"
#ifdef FEAT_FUEL
#include "fuel.h"
#endif
#ifdef FEAT_REALISTIC_PHYSICS
#include "wheelforces.h"
#endif
#ifdef FEAT_CHANGING_SKY
#include "daynight.h"
#endif
#ifdef FEAT_CINEMATIC_CAR_CAMERA
#include "carcamera.h"
#endif
#ifdef FEAT_SPEEDOMETER
#include "speedometer.h"
#endif
#ifdef FEAT_NAVIGATOR
#include "navigator.h"
#include "navshortcuts.h"
#endif

#define FEATURES_REPLAY_MAGIC	0x54414546	// "FEAT", changes at the end of a replay

// In a single game. After that the simulation keeps its features until the next one
#define MAX_SIM_CHANGES			64

struct SIM_CHANGE
{
	int frame;
	int state;		// all SIM_FEATURES from this frame on
};

struct SIM_CHANGES_HEADER
{
	u_int magic;
	u_int hash;
	int count;
};

static SIM_CHANGE simChanges[MAX_SIM_CHANGES];
static int numSimChanges = 0;
static int nextSimChange = 0;	// in a replay

static int startSimState = 0;
static int simState = 0;

#if defined(FEAT_CHANGING_SKY) || defined(FEAT_NAVIGATOR)
// Call it before reading from the disc in the pause menu. Returns the value for EndLoading
static int BeginLoading(void)
{
	int newLevel = NewLevel;

	ShowPauseMessage("Loading", "Please wait");

	// speech stops the spooling until it ends, and it's paused now
	if (spoolactive && XAPrepared())
	{
		StopXA();
		UnprepareXA();
		StartSpooling();
	}

	SpoolSYNC();

	// or the loading bar is drawn over the game
	NewLevel = 0;

	return newLevel;
}

static void EndLoading(int newLevel)
{
	NewLevel = newLevel;

	// SetCityType uses the first one as a buffer
	ClearOTagR((u_long*)MPBuff[0][0].ot, OTSIZE);
	ClearOTagR((u_long*)MPBuff[0][1].ot, OTSIZE);

	ShowPauseMessage(NULL, NULL);
}
#endif

#ifdef FEAT_CHANGING_SKY
// the sky itself changes in the next step of the simulation
static void SkyChanged(void)
{
	int newLevel;

	if (!IsDayNightDataMissing())
		return;

	newLevel = BeginLoading();
	LoadMissingDayNightData();
	EndLoading(newLevel);
}
#endif

#ifdef FEAT_NAVIGATOR
static void NavigatorChanged(void)
{
	int newLevel;

	if (AreShortcutsMissing())
	{
		newLevel = BeginLoading();
		NavigatorLoadShortcuts();
		EndLoading(newLevel);
	}

	NavigatorReset();
}
#endif

// Names are not translated. Features which don't work everywhere have it in the name
FEATURE gFeatures[] =
{
#ifdef FEAT_REALISTIC_PHYSICS
	{ "Realistic physics", FEATURE_DRIVING, &gRealisticPhysics, 1, NULL },
#endif
#ifdef FEAT_FUEL
	{ "Fuel consumption", FEATURE_DRIVING, &gFuelConsumption, 1, NULL },
#endif
#ifdef FEAT_DYNAMIC_WEATHER
	{ "Dynamic weather (Take a Ride)", FEATURE_DRIVING, &gDynamicWeather, 1, SkyChanged },
#endif
#ifdef FEAT_DAY_NIGHT_CYCLE
	{ "Day and night (Take a Ride)", FEATURE_DRIVING, &gDayNightCycle, 24, SkyChanged },
#endif
#ifdef FEAT_NAVIGATOR
	{ "Navigator", FEATURE_HUD, &gNavigator, 1, NavigatorChanged },
	{ "Navigator off-road", FEATURE_HUD, &gNavigatorOffRoad, 1, NavigatorChanged },
#endif
#ifdef FEAT_MODERN_MINIMAP
	{ "Modern minimap", FEATURE_HUD, &gModernMinimap, 1, InitOverheadMap },
#endif
#ifdef FEAT_MINIMAP_NORTH_AT_EDGE
	{ "North at the edge", FEATURE_HUD, &gMinimapNorthAtEdge, 1, NULL },
#endif
#ifdef FEAT_FAST_FULLSCREEN_MAP
	{ "Fast fullscreen map", FEATURE_HUD, &gFastFullscreenMap, 1, NULL },
#endif
#ifdef FEAT_SPEEDOMETER
	{ "Speedometer", FEATURE_HUD, &gSpeedometer, 1, NULL },
#endif
#ifdef FEAT_TIMER_TENTHS
	{ "Tenths in timers", FEATURE_HUD, &gTimerTenths, 1, NULL },
#endif
#ifdef FEAT_TANNER_SAY_HEY_ON_ENTER_CAR
	{ "Always say Hey", FEATURE_OTHER, &gAlwaysSayHeyOnEnterCar, 1, NULL },
#endif
#ifdef FEAT_TANNER_SAY_HEY_ON_EXIT_CAR
	{ "Say Hey when exiting cars", FEATURE_OTHER, &gAlwaysSayHeyOnExitCar, 1, NULL },
#endif
#ifdef FEAT_CINEMATIC_CAR_CAMERA
	{ "Cinematic car camera", FEATURE_OTHER, &gCinematicCarCamera, 1, NULL },
#endif
#ifdef FEAT_SURVIVAL_CAR_SELECT
	{ "Survival car select (next game)", FEATURE_OTHER, &gSurvivalCarSelect, 1, NULL },
#endif
#ifdef FEAT_SURVIVAL_COP_TWEAKS
	{ "Survival cop tweaks (next game)", FEATURE_OTHER, &gSurvivalCopTweaks, 1, NULL },
#endif
#if defined(FEAT_LOW_CPU_WAIT) && !defined(PSX)
	{ "Low CPU usage", FEATURE_OTHER, &g_cfg_lowCpuWait, 1, NULL },
#endif
	{ NULL }
};

void ToggleFeature(FEATURE* feature)
{
	if (*feature->setting)
	{
		feature->lastOn = *feature->setting;
		*feature->setting = 0;
	}
	else
	{
		*feature->setting = feature->lastOn ? feature->lastOn : feature->defaultOn;
	}

	if (feature->changed)
		feature->changed();
}

// what the settings ask for, in the current type of game
static int GetWantedSimState(void)
{
	int state = 0;

#ifdef FEAT_FUEL
	if (gFuelConsumption && NumPlayers == 1)
		state |= SIM_FEATURE_FUEL;
#endif
#ifdef FEAT_REALISTIC_PHYSICS
	if (gRealisticPhysics)
		state |= SIM_FEATURE_PHYSICS;
#endif
#ifdef FEAT_CHANGING_SKY
	int dynamicWeather, dayMinutes;

	GetWantedDayNight(&dynamicWeather, &dayMinutes);

	if (dynamicWeather)
		state |= SIM_FEATURE_WEATHER;

	state |= dayMinutes << SIM_FEATURE_DAY_SHIFT;
#endif

	return state;
}

static void ApplyCarFeatures(int state)
{
#ifdef FEAT_FUEL
	gFuelActive = (state & SIM_FEATURE_FUEL) != 0;
#endif
#ifdef FEAT_REALISTIC_PHYSICS
	gRealisticPhysicsActive = (state & SIM_FEATURE_PHYSICS) != 0;
#endif
}

// Call it at the start of every game, restart and replay, after the features are initialised
void InitSimFeatures(void)
{
	nextSimChange = 0;

	// recorded chases have their own rules
	if (_CutRec_IsOn())
	{
		numSimChanges = 0;
	}
	else if (NoPlayerControl == 0)
	{
		numSimChanges = 0;
		startSimState = simState = GetWantedSimState();
	}
	else
	{
		// The game could have ended with other features. The sky does the same in InitDayNight
		ApplyCarFeatures(startSimState);
	}
}

// Call it at the start of every step of the simulation.
// A replay changes the features in the same steps as the recorded game, or it goes out of sync
void StepSimFeatures(void)
{
	SIM_CHANGE* change = NULL;

	if (_CutRec_IsOn())
		return;

	if (NoPlayerControl == 0)
	{
		int state = GetWantedSimState();

		if (state != simState && numSimChanges < MAX_SIM_CHANGES)
		{
			change = &simChanges[numSimChanges++];
			change->frame = CameraCnt;
			change->state = simState = state;
		}
	}
	else if (nextSimChange < numSimChanges && simChanges[nextSimChange].frame <= CameraCnt)
	{
		change = &simChanges[nextSimChange++];
	}

	if (!change)
		return;

	ApplyCarFeatures(change->state);

#ifdef FEAT_CHANGING_SKY
	ChangeDayNight((change->state & SIM_FEATURE_WEATHER) != 0, change->state >> SIM_FEATURE_DAY_SHIFT);
#endif
}

int GetStartSimFeatures(void)
{
	return startSimState;
}

// all that is turned on after the start of the current replay. Day minutes are mixed, they just can't be 0
int GetReplaySimFeatures(void)
{
	int i;
	int state = 0;

	if (NoPlayerControl == 0)
		return 0;

	for (i = 0; i < numSimChanges; i++)
		state |= simChanges[i].state;

	return state;
}

static u_int HashReplay(char* replay, char* end)
{
	u_int hash = 2166136261u;

	while (replay < end)
		hash = (hash ^ (u_char)*replay++) * 16777619u;

	return hash;
}

// Call it after the rest of the replay is written. Returns the size
int SaveSimFeatures(char* replay, char* pt)
{
	SIM_CHANGES_HEADER header;

	header.magic = FEATURES_REPLAY_MAGIC;
	header.hash = HashReplay(replay, pt);
	header.count = numSimChanges;

	memcpy((u_char*)pt, (u_char*)&header, sizeof(header));
	memcpy((u_char*)pt + sizeof(header), (u_char*)simChanges, numSimChanges * sizeof(SIM_CHANGE));

	return sizeof(header) + numSimChanges * sizeof(SIM_CHANGE);
}

// Call it after the rest of the replay is loaded
void LoadSimFeatures(char* replay, char* pt)
{
	SIM_CHANGES_HEADER header;

	startSimState = 0;
	numSimChanges = 0;

#ifdef FEAT_FUEL
	if (gFuelActive)
		startSimState |= SIM_FEATURE_FUEL;
#endif
#ifdef FEAT_REALISTIC_PHYSICS
	if (gRealisticPhysicsActive)
		startSimState |= SIM_FEATURE_PHYSICS;
#endif

	memcpy((u_char*)&header, (u_char*)pt, sizeof(header));

	// Old replays end before this, and here there can be a part of another one. The hash is for that
	if (header.magic != FEATURES_REPLAY_MAGIC || header.count < 0 || header.count > MAX_SIM_CHANGES ||
		header.hash != HashReplay(replay, pt))
		return;

	numSimChanges = header.count;
	memcpy((u_char*)simChanges, (u_char*)pt + sizeof(header), numSimChanges * sizeof(SIM_CHANGE));
}

#endif // ENABLE_GAME_ENCHANCEMENTS
