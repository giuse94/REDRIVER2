#ifndef DAYNIGHT_H
#define DAYNIGHT_H

#ifdef FEAT_CHANGING_SKY

#define DAYNIGHT_REPLAY_MAGIC	0x59414400	// "DAY", marks the replays recorded with a changing sky. The low byte has the flags

extern int gDynamicWeather;		// setting from config.ini
extern int gDayNightCycle;		// setting from config.ini, minutes of a full day
extern int gDayNightActive;		// the time or the weather changes in the current game or replay

extern void InitDayNight(void);
extern void LoadDayNightData(void);
extern void StepDayNight(void);

// changes while playing
extern void GetWantedDayNight(int* dynamicWeather, int* dayMinutes);
extern int IsDayNightDataMissing(void);
extern void LoadMissingDayNightData(void);
extern void ChangeDayNight(int dynamicWeather, int dayMinutes);

// light of the city
extern int GetDayNightAmbient(void);
extern int GetSunlight(void);
extern int GetOvercast(void);
extern int IsLightningAllowed(void);
extern int AreLightsOn(int original);

// roads and rain
extern int IsRoadWet(void);
extern int GetRainDropCount(void);

// sky
extern int GetSkyFade(void);
extern int IsMoonSky(void);
extern int GetSunVisibility(void);
extern uint GetNextSkyTexture(int page);
extern void GetSkyColour(CVECTOR* colour, int next);

// replays
extern void SaveDayNightSettings(int* data);
extern void LoadDayNightSettings(int* data);

#endif // FEAT_CHANGING_SKY

#endif
