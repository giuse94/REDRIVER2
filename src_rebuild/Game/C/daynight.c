#include "driver2.h"

#ifdef FEAT_CHANGING_SKY

#include "daynight.h"
#include "system.h"
#include "mission.h"
#include "glaunch.h"
#include "main.h"
#include "debris.h"
#include "sky.h"
#include "cars.h"
#include "features.h"
#include "camera.h"

#ifdef FEAT_DAY_NIGHT_CYCLE
#include "nighttextures.h"
#include "models.h"
#include "objanim.h"
#endif

#include "PsyX/PsyX_render.h"

#include <stdlib.h>
#include <time.h>

// the simulation does 30 steps per second
#define STEPS_PER_SECOND		30

// both the sky and the light change in this time
#define SKY_FADE_STEPS			(10 * STEPS_PER_SECOND)
#define RAIN_FADE_STEPS			(15 * STEPS_PER_SECOND)

// wetness has more precision here, because it changes slowly
#define WETNESS_MAX				7000
#define WETNESS_PRECISION		64
#define WETNESS_RISE			(WETNESS_MAX * WETNESS_PRECISION / (30 * STEPS_PER_SECOND))
#define WETNESS_FALL			(WETNESS_MAX * WETNESS_PRECISION / (120 * STEPS_PER_SECOND))

// tyres don't squeal over this wetness
#define WETNESS_WET_ROAD		1500

// drops added in a frame when it rains most. Original rain goes from 0 to 32
#define RAIN_MAX_DROPS			28

#define MIN_CYCLE_MINUTES		4
#define MAX_CYCLE_MINUTES		1440

// street lights and headlights, as a part of dusk and dawn
#define DUSK_LIGHTS_ON			(ONE * 6 / 10)
#define DAWN_LIGHTS_OFF			(ONE * 4 / 10)

// Part of dusk and dawn where walls still have the light of the sun.
// The rest is the same light as in the original dusk
#define SUNLIGHT_PART			(ONE * 3 / 10)

// how much the original sky changes its brightness
#define DUSK_SKY_LEVELS			117
#define DAWN_SKY_LEVELS			100

// size of a sky in SKY*.RAW, and place of its textures
#define SKY_SIZE				0x10000
#define SKY_PAGE_SIZE			256
#define SKY_PIECE_WIDTH			128
#define SKY_PIECE_HEIGHT		84

// skies in the order of SKY*.RAW
enum SKY_TYPE
{
	SKY_DAY = 0,
	SKY_NIGHT,
	SKY_OVERCAST,
	SKY_DAWN,
	SKY_DUSK,

	NUM_SKIES
};

enum WEATHER_STAGE
{
	STAGE_CLEAR = 0,
	STAGE_CLOUDS_BEFORE_RAIN,
	STAGE_RAIN,
	STAGE_CLOUDS_AFTER_RAIN,

	NUM_WEATHER_STAGES
};

// shortest and longest time of every stage, in seconds
static const int weatherStageTime[NUM_WEATHER_STAGES][2] =
{
	{ 240, 480 },
	{ 60, 120 },
	{ 120, 240 },
	{ 60, 120 },
};

#ifdef FEAT_DAY_NIGHT_CYCLE
// parts of a full day, out of 12. The order is the same as TIMEOFDAY
static const int timeParts[4] = { 1, 6, 1, 4 };
#endif

// what makes a replay the same as the recorded game
struct DAYNIGHT_SETTINGS
{
	int dynamicWeather;
	int dayMinutes;		// 0 if the time doesn't change
	int startTime;
	int startWeather;
	u_int seed;
};

int gDynamicWeather = 0;
int gDayNightCycle = 0;
int gDayNightActive = 0;

static DAYNIGHT_SETTINGS startSettings;	// at the start of the game
static DAYNIGHT_SETTINGS settings;		// now, the first two can be changed in the pause menu

static int timeStep;			// steps from the beginning of the current time of day

static u_int weatherSeed;
static int weatherStage;
static int weatherTimer;
static int currentWeather;
static int overcastSteps;		// 0..SKY_FADE_STEPS
static int rainSteps;			// 0..RAIN_FADE_STEPS
static int preciseWetness;

static int skyShown;			// what is in VRAM
static int skyNext;				// what is going to replace it
static int skyFadeSteps;		// 0 if the sky is not changing

static char* skyData = NULL;
static TextureID skyTextures[NUM_SKIES][2];

static int Lerp(int from, int to, int amount)
{
	return from + (to - from) * amount / ONE;
}

// it has its own random numbers, or traffic and police would change
static int GetWeatherRandom(int min, int max)
{
	weatherSeed = weatherSeed * 1103515245 + 12345;

	return min + (int)((weatherSeed >> 16 & 0x7fff) * (max - min) / 0x7fff);
}

// steps of the current time of day
static int GetTimeLength(void)
{
#ifdef FEAT_DAY_NIGHT_CYCLE
	return settings.dayMinutes * 60 * STEPS_PER_SECOND / 12 * timeParts[gTimeOfDay];
#else
	return 1;
#endif
}

// 0..ONE
static int GetTimeProgress(void)
{
	return (int)((long long)timeStep * ONE / GetTimeLength());
}

// how much dawn or dusk have changed the sky
static int GetSkyLevel(void)
{
	if (settings.dayMinutes == 0)
		return DawnCount >> 5;

	return GetTimeProgress() * (gTimeOfDay == TIME_DAWN ? DAWN_SKY_LEVELS : DUSK_SKY_LEVELS) / ONE;
}

static void SetWeatherStage(int stage)
{
	weatherStage = stage;
	weatherTimer = GetWeatherRandom(weatherStageTime[stage][0], weatherStageTime[stage][1]) * STEPS_PER_SECOND;
}

static int GetWantedSky(void)
{
	if (gTimeOfDay == TIME_NIGHT)
		return SKY_NIGHT;

	if (weatherStage != STAGE_CLEAR)
		return SKY_OVERCAST;

	if (gTimeOfDay == TIME_DAWN)
		return SKY_DAWN;

	if (gTimeOfDay == TIME_DUSK)
		return SKY_DUSK;

	return SKY_DAY;
}

static void ShowSky(int sky)
{
	RECT16 rect;

	skyShown = skyNext = sky;
	skyFadeSteps = 0;

	setRECT(&rect, 320, 0, 128, 256);
	LoadImage(&rect, (u_long*)(skyData + sky * SKY_SIZE));
}

#ifdef FEAT_DAY_NIGHT_CYCLE
// everything else which is different at night
static void UpdateNight(void)
{
	gNight = gTimeOfDay == TIME_NIGHT;

	SetCityTextures(gNight);
	InitCyclingPals();
	UpdateLitSprites();
}

static void StepTime(void)
{
	int i;

	// the original dawn and dusk are not used
	DawnCount = 0;

	// headlights don't go on all together
	if (AreLightsOn(0))
	{
		for (i = 0; i < MAX_CARS; i++)
		{
			if (lightsOnDelay[i] > 0)
				lightsOnDelay[i]--;
		}
	}

	if (++timeStep < GetTimeLength())
		return;

	timeStep = 0;
	gTimeOfDay = (gTimeOfDay + 1) & 3;

	if (gTimeOfDay == TIME_DUSK)
	{
		for (i = 0; i < MAX_CARS; i++)
			lightsOnDelay[i] = i * 11;
	}
	else if (gTimeOfDay == TIME_NIGHT || gTimeOfDay == TIME_DAWN)
	{
		UpdateNight();
	}
}
#endif

static int CanSkyChange(void)
{
	return GameType == GAME_TAKEADRIVE && NumPlayers == 1;
}

// settings from config.ini or from the pause menu, 0 if they can't be used in this game
void GetWantedDayNight(int* dynamicWeather, int* dayMinutes)
{
	*dynamicWeather = 0;
	*dayMinutes = 0;

	if (!CanSkyChange())
		return;

	*dynamicWeather = gDynamicWeather != 0;

	if (gDayNightCycle > 0)
		*dayMinutes = MIN(MAX(gDayNightCycle, MIN_CYCLE_MINUTES), MAX_CYCLE_MINUTES);
}

// the replay changes the sky after its start
static int IsSkyChangedLater(void)
{
	int features = GetReplaySimFeatures();

	return (features & SIM_FEATURE_WEATHER) || features >> SIM_FEATURE_DAY_SHIFT;
}

static int GetStageOfWeather(int weather)
{
	if (weather == WEATHER_RAIN)
		return STAGE_RAIN;

	if (weather == WEATHER_WET)
		return STAGE_CLOUDS_BEFORE_RAIN;

	return STAGE_CLEAR;
}

// place of the current light in the time of day
static int GetStartTimeStep(void)
{
	int level, maxLevel;

	if (settings.dayMinutes == 0)
		return 0;

	// day and night start from the middle, or it takes too long to see a change
	if (gTimeOfDay == TIME_DAY || gTimeOfDay == TIME_NIGHT)
		return GetTimeLength() / 2;

	// it's 0 when the game starts
	level = DawnCount >> 5;
	maxLevel = gTimeOfDay == TIME_DAWN ? DAWN_SKY_LEVELS : DUSK_SKY_LEVELS;

	return MIN(GetTimeLength() * MIN(level, maxLevel) / maxLevel, GetTimeLength() - 1);
}

// everything starts from the current time and weather
static void StartDayNight(void)
{
	currentWeather = gWeather;
	timeStep = GetStartTimeStep();

	SetWeatherStage(GetStageOfWeather(gWeather));

	overcastSteps = gWeather != WEATHER_NONE ? SKY_FADE_STEPS : 0;
	rainSteps = gWeather == WEATHER_RAIN ? RAIN_FADE_STEPS : 0;

	// rain is never delayed
	gEffectsTimer = 41;
	gRainCount = 0;

	// it's already in VRAM, or it's going to be loaded
	skyShown = skyNext = GetWantedSky();
	skyFadeSteps = 0;
}

// Puts back the sky and the textures for the current time and weather
static void ResetSky(void)
{
	weatherStage = GetStageOfWeather(gWeather);

	if (skyData)
		ShowSky(GetWantedSky());

#ifdef FEAT_DAY_NIGHT_CYCLE
	if (AreCityTexturesLoaded())
		UpdateNight();
#endif
}

// call it after the mission is loaded, before the city. Every game, restart and replay goes here
void InitDayNight(void)
{
#ifdef FEAT_DAY_NIGHT_CYCLE
	// the next city is loaded with its own textures
	if (NewLevel)
		FreeCityTextures();
#endif

	// a replay changes the sky in the same way as the recorded game
	if (NoPlayerControl == 0)
	{
		GetWantedDayNight(&startSettings.dynamicWeather, &startSettings.dayMinutes);
		startSettings.startTime = gTimeOfDay;
		startSettings.startWeather = gWeather;
		startSettings.seed = (u_int)time(NULL);
	}

	settings = startSettings;
	gDayNightActive = (settings.dynamicWeather || settings.dayMinutes) && CanSkyChange();

	// a replay can also turn them on later
	if (gDayNightActive || CanSkyChange() && IsSkyChangedLater())
	{
		gTimeOfDay = settings.startTime;
		gWeather = settings.startWeather;
		gNight = gTimeOfDay == TIME_NIGHT;
	}

	if (gDayNightActive)
	{
		weatherSeed = settings.seed;
		StartDayNight();
		preciseWetness = gWeather == WEATHER_RAIN ? WETNESS_MAX * WETNESS_PRECISION : 0;
	}

	// A new level loads the sky and the textures later, a restart needs them back.
	// They could have changed even if the options are off now
	if (NewLevel == 0)
		ResetSky();
}

// Call it at the beginning of a step, in the game and in its replay. 0 turns an option off
void ChangeDayNight(int dynamicWeather, int dayMinutes)
{
	int weatherChanged = dynamicWeather != settings.dynamicWeather;
	int timeChanged = dayMinutes != settings.dayMinutes;

	if (!CanSkyChange() || !weatherChanged && !timeChanged)
		return;

	// the pause menu and replays load it earlier, so it's only for when there was not enough memory
	if (!skyData)
		return;

	settings.dynamicWeather = dynamicWeather;
	settings.dayMinutes = dayMinutes;

	if (!gDayNightActive)
	{
		gDayNightActive = 1;

		// not the same weather every time it's turned on
		weatherSeed = settings.seed + CameraCnt;
		StartDayNight();
		preciseWetness = MIN(wetness, WETNESS_MAX) * WETNESS_PRECISION;
		return;
	}

	// back to the start of the game, what is off can't change anymore
	if (timeChanged && dayMinutes == 0)
	{
		gTimeOfDay = settings.startTime;
		DawnCount = 0;

#ifdef FEAT_DAY_NIGHT_CYCLE
		UpdateNight();
#endif
	}

	if (!dynamicWeather && dayMinutes == 0)
	{
		gDayNightActive = 0;
		gWeather = settings.startWeather;
		wetness = gWeather == WEATHER_RAIN ? WETNESS_MAX : 0;
		ResetSky();
		return;
	}

	if (timeChanged)
		timeStep = GetStartTimeStep();

	// it changes gradually
	if (weatherChanged && !dynamicWeather)
		SetWeatherStage(GetStageOfWeather(settings.startWeather));
}

// Skies fade one over the other, but VRAM has room just for one.
// So the next one is drawn from its own textures, with the same coordinates as the two VRAM pages
static void CreateSkyTextures(int sky)
{
	u_int* pixels;
	u_char* data;
	u_short* clut;
	u_short colour;
	int page, x, y, index;

	pixels = (u_int*)malloc(SKY_PAGE_SIZE * SKY_PAGE_SIZE * sizeof(u_int));

	if (!pixels)
		return;

	data = (u_char*)skyData + sky * SKY_SIZE;

	for (page = 0; page < 2; page++)
	{
		for (y = 0; y < SKY_PAGE_SIZE; y++)
		{
			for (x = 0; x < SKY_PAGE_SIZE; x++)
			{
				// palettes are in the last lines
				if (y >= SKY_PIECE_HEIGHT * 3)
				{
					pixels[y * SKY_PAGE_SIZE + x] = 0;
					continue;
				}

				clut = (u_short*)(data + (SKY_PIECE_HEIGHT * 3 + y / SKY_PIECE_HEIGHT) * SKY_PAGE_SIZE) +
					(page * 2 + x / SKY_PIECE_WIDTH) * 16;

				index = data[y * SKY_PAGE_SIZE + page * (SKY_PAGE_SIZE / 2) + x / 2];
				colour = clut[(x & 1) ? index >> 4 : index & 15];

				pixels[y * SKY_PAGE_SIZE + x] =
					(colour & 31) << 3 | (colour >> 5 & 31) << 11 | (colour >> 10 & 31) << 19 | 255u << 24;
			}
		}

		skyTextures[sky][page] = GR_CreateRGBATexture(SKY_PAGE_SIZE, SKY_PAGE_SIZE, (u_char*)pixels);
	}

	free(pixels);
}

static void FreeDayNightData(void)
{
	int sky, page;

	free(skyData);
	skyData = NULL;

#ifdef FEAT_DAY_NIGHT_CYCLE
	FreeCityTextures();
#endif

	for (sky = 0; sky < NUM_SKIES; sky++)
	{
		for (page = 0; page < 2; page++)
		{
			if (skyTextures[sky][page])
				GR_DestroyTexture(skyTextures[sky][page]);

			skyTextures[sky][page] = 0;
		}
	}
}

static int LoadSkies(void)
{
	char name[16];
	int sky;

	skyData = (char*)malloc(SKY_SIZE * NUM_SKIES);

	if (!skyData)
	{
		printWarning("Day and night: not enough memory\n");
		return 0;
	}

	sprintf(name, "DATA\\SKY%d.RAW", GameLevel);
	LoadfileSeg(name, skyData, 0, SKY_SIZE * NUM_SKIES);

	for (sky = 0; sky < NUM_SKIES; sky++)
		CreateSkyTextures(sky);

	return 1;
}

static void LoadNightTextures(void)
{
#ifdef FEAT_DAY_NIGHT_CYCLE
	if (!LoadCityTextures())
		printWarning("Day and night: can't load the textures\n");
#endif
}

// keeps in memory all that is needed while playing, so nothing is read from the disc later
void LoadDayNightData(void)
{
	// it was for the previous city
	FreeDayNightData();

	if (!gDayNightActive && !(CanSkyChange() && IsSkyChangedLater()))
		return;

	if (!LoadSkies())
	{
		gDayNightActive = 0;
		return;
	}

	if (settings.dayMinutes || GetReplaySimFeatures() >> SIM_FEATURE_DAY_SHIFT)
		LoadNightTextures();
}

static int AreNightTexturesMissing(void)
{
#ifdef FEAT_DAY_NIGHT_CYCLE
	return !AreCityTexturesLoaded();
#else
	return 0;
#endif
}

// the options were changed in the pause menu, and the city was loaded without them
int IsDayNightDataMissing(void)
{
	int dynamicWeather, dayMinutes;

	GetWantedDayNight(&dynamicWeather, &dayMinutes);

	return (dynamicWeather || dayMinutes) && !skyData || dayMinutes && AreNightTexturesMissing();
}

void LoadMissingDayNightData(void)
{
	int dynamicWeather, dayMinutes;

	GetWantedDayNight(&dynamicWeather, &dayMinutes);

	if ((dynamicWeather || dayMinutes) && !skyData && !LoadSkies())
		return;

	if (dayMinutes && AreNightTexturesMissing())
		LoadNightTextures();
}

static void StepWeather(void)
{
	int weather;

	if (settings.dynamicWeather && --weatherTimer <= 0)
		SetWeatherStage((weatherStage + 1) % NUM_WEATHER_STAGES);

	if (weatherStage != STAGE_CLEAR)
		overcastSteps = MIN(overcastSteps + 1, SKY_FADE_STEPS);
	else
		overcastSteps = MAX(overcastSteps - 1, 0);

	// it starts to rain when the sky is ready
	if (weatherStage == STAGE_RAIN && overcastSteps == SKY_FADE_STEPS)
		rainSteps = MIN(rainSteps + 1, RAIN_FADE_STEPS);
	else if (weatherStage != STAGE_RAIN)
		rainSteps = MAX(rainSteps - 1, 0);

	if (rainSteps > 0)
		preciseWetness = MIN(preciseWetness + WETNESS_RISE * rainSteps / RAIN_FADE_STEPS, WETNESS_MAX * WETNESS_PRECISION);
	else
		preciseWetness = MAX(preciseWetness - WETNESS_FALL, 0);

	wetness = preciseWetness / WETNESS_PRECISION;

	if (rainSteps > 0)
		weather = WEATHER_RAIN;
	else if (weatherStage != STAGE_CLEAR)
		weather = WEATHER_WET;
	else
		weather = WEATHER_NONE;

	// only when it changes, because there is a place in Havana with its own weather
	if (weather != currentWeather)
		gWeather = currentWeather = weather;
}

static void StepSky(void)
{
	if (skyFadeSteps == 0)
	{
		if (GetWantedSky() == skyShown)
			return;

		skyNext = GetWantedSky();
	}

	if (++skyFadeSteps >= SKY_FADE_STEPS)
		ShowSky(skyNext);
}

// Called once for every step of the simulation. Wetness changes the grip,
// so nothing here can depend on what is drawn
void StepDayNight(void)
{
	if (!gDayNightActive)
		return;

#ifdef FEAT_DAY_NIGHT_CYCLE
	if (settings.dayMinutes)
		StepTime();
#endif

	StepWeather();
	StepSky();
}

int GetOvercast(void)
{
	return overcastSteps * ONE / SKY_FADE_STEPS;
}

// Walls have a different light on each side only in a clear day. ONE is the full effect
int GetSunlight(void)
{
	int progress, sunlight;

	sunlight = gTimeOfDay == TIME_DAY ? ONE : 0;

	if (settings.dayMinutes)
	{
		progress = GetTimeProgress();

		if (gTimeOfDay == TIME_DUSK)
			sunlight = MAX(ONE - progress * ONE / SUNLIGHT_PART, 0);
		else if (gTimeOfDay == TIME_DAWN)
			sunlight = MAX(ONE - (ONE - progress) * ONE / SUNLIGHT_PART, 0);
	}

	return sunlight * (ONE - GetOvercast()) / ONE;
}

// Light of dusk, and of dawn when it goes backwards. It starts from day and ends with the same light as night
static int GetDuskAmbient(int progress)
{
	int clear;

	if (progress < SUNLIGHT_PART)
		clear = Lerp(128, 96, progress * ONE / SUNLIGHT_PART);
	else
		clear = Lerp(96, 45, (progress - SUNLIGHT_PART) * ONE / (ONE - SUNLIGHT_PART));

	return Lerp(clear, Lerp(78, 45, progress), GetOvercast());
}

// same values as the original ones, but clear and overcast are mixed
int GetDayNightAmbient(void)
{
	int clear, overcast;

	if (settings.dayMinutes)
	{
		if (gTimeOfDay == TIME_DUSK)
			return GetDuskAmbient(GetTimeProgress());

		if (gTimeOfDay == TIME_DAWN)
			return GetDuskAmbient(ONE - GetTimeProgress());
	}

	switch (gTimeOfDay)
	{
		case TIME_DAWN:
			clear = overcast = MIN((DawnCount >> 7) + 26, 96);
			break;
		case TIME_DUSK:
			clear = MAX(96 - (DawnCount >> 5), 45);
			overcast = MAX(78 - (DawnCount >> 7), 45);
			break;
		case TIME_NIGHT:
			clear = overcast = 128;
			break;
		default:
			clear = 128;
			overcast = 78;
	}

	return Lerp(clear, overcast, GetOvercast());
}

// not when rain is just starting or ending
int IsLightningAllowed(void)
{
	return !gDayNightActive || rainSteps == 0 || rainSteps == RAIN_FADE_STEPS;
}

int AreLightsOn(int original)
{
	if (!gDayNightActive || settings.dayMinutes == 0)
		return original;

	if (gTimeOfDay == TIME_DUSK)
		return GetTimeProgress() >= DUSK_LIGHTS_ON;

	if (gTimeOfDay == TIME_DAWN)
		return GetTimeProgress() < DAWN_LIGHTS_OFF;

	return gTimeOfDay == TIME_NIGHT;
}

int IsRoadWet(void)
{
	if (gDayNightActive)
		return wetness > WETNESS_WET_ROAD;

	return gWeather == WEATHER_RAIN || gWeather == WEATHER_WET;
}

// negative if the original rain has to be used
int GetRainDropCount(void)
{
	if (!gDayNightActive || rainSteps == 0)
		return -1;

	return 1 + RAIN_MAX_DROPS * rainSteps / RAIN_FADE_STEPS;
}

// how much of the next sky is visible, ONE is all of it
int GetSkyFade(void)
{
	return skyFadeSteps * ONE / SKY_FADE_STEPS;
}

int IsMoonSky(void)
{
	return skyShown == SKY_NIGHT || skyNext == SKY_NIGHT;
}

// The sun and the moon fade together with their sky. ONE is fully visible
int GetSunVisibility(void)
{
	int sky = IsMoonSky() ? SKY_NIGHT : SKY_DAY;
	int fade = GetSkyFade();
	int visible = 0;

	if (skyShown == sky)
		visible += ONE - fade;

	if (skyNext == sky)
		visible += fade;

	// the night sky is used for any weather, but there is no moon in the rain
	if (sky == SKY_NIGHT)
		visible = visible * (ONE - GetOvercast()) / ONE;

	return visible;
}

uint GetNextSkyTexture(int page)
{
	return skyTextures[skyNext][page];
}

// brightness of the sky which is shown, or of the next one
void GetSkyColour(CVECTOR* colour, int next)
{
	int sky = next ? skyNext : skyShown;
	int level = GetSkyLevel();
	int red = 128;
	int blue = 128;

	if (sky != SKY_DAY && sky != SKY_NIGHT)
	{
		if (gTimeOfDay == TIME_DAWN)
		{
			red = level + 41;
			blue = level + 28;
		}
		else if (gTimeOfDay == TIME_DUSK)
		{
			red = 143 - level;
			blue = 128 - level;
		}
		else if (gTimeOfDay == TIME_NIGHT)
		{
			// the last light of dusk
			red = blue = 26;
		}
	}

	colour->r = MIN(MAX(red, 26), 128);
	colour->g = colour->b = MIN(MAX(blue, 26), 128);
}

// puts the settings at the start of the last game in three numbers of the replay header
void SaveDayNightSettings(int* data)
{
	data[0] = DAYNIGHT_REPLAY_MAGIC | (startSettings.dynamicWeather ? 1 : 0);
	data[1] = (int)startSettings.seed;
	data[2] = startSettings.startTime | startSettings.startWeather << 8 | startSettings.dayMinutes << 16;
}

void LoadDayNightSettings(int* data)
{
	ClearMem((char*)&startSettings, sizeof(startSettings));

	if ((data[0] & ~255) != DAYNIGHT_REPLAY_MAGIC)
		return;

	startSettings.dynamicWeather = data[0] & 1;
	startSettings.seed = (u_int)data[1];
	startSettings.startTime = data[2] & 3;
	startSettings.startWeather = (data[2] >> 8 & 255) % 3;

#ifdef FEAT_DAY_NIGHT_CYCLE
	startSettings.dayMinutes = MIN(data[2] >> 16 & 0xffff, MAX_CYCLE_MINUTES);
#endif
}

#endif // FEAT_CHANGING_SKY
