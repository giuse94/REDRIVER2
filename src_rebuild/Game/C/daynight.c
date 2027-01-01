#include "driver2.h"

#ifdef FEAT_CHANGING_SKY

#include "daynight.h"
#include "system.h"
#include "mission.h"
#include "glaunch.h"
#include "main.h"
#include "debris.h"
#include "sky.h"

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

// what makes a replay the same as the recorded game
struct DAYNIGHT_SETTINGS
{
	int dynamicWeather;
	int startTime;
	int startWeather;
	u_int seed;
};

int gDynamicWeather = 0;
int gDayNightActive = 0;

static DAYNIGHT_SETTINGS settings;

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

// call it after the mission is loaded, before the city. Every game, restart and replay goes here
void InitDayNight(void)
{
	// a replay changes the sky in the same way as the recorded game
	if (NoPlayerControl == 0)
	{
		settings.dynamicWeather = gDynamicWeather && GameType == GAME_TAKEADRIVE && NumPlayers == 1;
		settings.startTime = gTimeOfDay;
		settings.startWeather = gWeather;
		settings.seed = (u_int)time(NULL);
	}

	gDayNightActive = settings.dynamicWeather && GameType == GAME_TAKEADRIVE && NumPlayers == 1;

	if (!gDayNightActive)
		return;

	gTimeOfDay = settings.startTime;
	gWeather = currentWeather = settings.startWeather;
	gNight = gTimeOfDay == TIME_NIGHT;

	weatherSeed = settings.seed;

	if (gWeather == WEATHER_RAIN)
		SetWeatherStage(STAGE_RAIN);
	else if (gWeather == WEATHER_WET)
		SetWeatherStage(STAGE_CLOUDS_BEFORE_RAIN);
	else
		SetWeatherStage(STAGE_CLEAR);

	overcastSteps = gWeather != WEATHER_NONE ? SKY_FADE_STEPS : 0;
	rainSteps = gWeather == WEATHER_RAIN ? RAIN_FADE_STEPS : 0;
	preciseWetness = gWeather == WEATHER_RAIN ? WETNESS_MAX * WETNESS_PRECISION : 0;

	// rain is never delayed
	gEffectsTimer = 41;
	gRainCount = 0;

	// a new level loads the sky later, a restart needs it back
	skyShown = skyNext = GetWantedSky();
	skyFadeSteps = 0;

	if (NewLevel == 0 && skyData)
		ShowSky(skyShown);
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

// keeps in memory all that is needed while playing, so nothing is read from the disc later
void LoadDayNightData(void)
{
	char name[16];
	int sky;

	// it was for the previous city
	FreeDayNightData();

	if (!gDayNightActive)
		return;

	skyData = (char*)malloc(SKY_SIZE * NUM_SKIES);

	if (!skyData)
	{
		printWarning("Day and night: not enough memory\n");
		gDayNightActive = 0;
		return;
	}

	sprintf(name, "DATA\\SKY%d.RAW", GameLevel);
	LoadfileSeg(name, skyData, 0, SKY_SIZE * NUM_SKIES);

	for (sky = 0; sky < NUM_SKIES; sky++)
		CreateSkyTextures(sky);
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
	if (gTimeOfDay != TIME_DAY)
		return 0;

	return ONE - GetOvercast();
}

// same values as the original ones, but clear and overcast are mixed
int GetDayNightAmbient(void)
{
	int clear, overcast;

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

// The sun and the moon fade together with their sky. ONE is fully visible
int GetSunVisibility(void)
{
	int fade = GetSkyFade();
	int visible = 0;

	if (gTimeOfDay == TIME_NIGHT)
	{
		// the night sky is used for any weather, but there is no moon in the rain
		return ONE - GetOvercast();
	}

	if (skyShown == SKY_DAY)
		visible += ONE - fade;

	if (skyNext == SKY_DAY && fade)
		visible += fade;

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
	int level = DawnCount >> 5;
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
	}

	colour->r = MIN(MAX(red, 26), 128);
	colour->g = colour->b = MIN(MAX(blue, 26), 128);
}

// puts the settings of the last game in three numbers of the replay header
void SaveDayNightSettings(int* data)
{
	data[0] = gDayNightActive ? DAYNIGHT_REPLAY_MAGIC | (settings.dynamicWeather ? 1 : 0) : 0;
	data[1] = (int)settings.seed;
	data[2] = settings.startTime | settings.startWeather << 8;
}

void LoadDayNightSettings(int* data)
{
	ClearMem((char*)&settings, sizeof(settings));

	if ((data[0] & ~255) != DAYNIGHT_REPLAY_MAGIC)
		return;

	settings.dynamicWeather = data[0] & 1;
	settings.seed = (u_int)data[1];
	settings.startTime = data[2] & 3;
	settings.startWeather = (data[2] >> 8 & 255) % 3;
}

#endif // FEAT_CHANGING_SKY
