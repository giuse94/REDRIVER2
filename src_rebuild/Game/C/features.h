#ifndef FEATURES_H
#define FEATURES_H

#if ENABLE_GAME_ENCHANCEMENTS

enum FEATURE_GROUP
{
	FEATURE_DRIVING = 0,
	FEATURE_HUD,
	FEATURE_OTHER,

	NUM_FEATURE_GROUPS
};

// An option which can be changed in the pause menu.
// Every new feature needs its line in the table in features.c
struct FEATURE
{
	char* name;
	int group;
	int* setting;			// the variable with the value from config.ini
	int defaultOn;			// value used to turn it on, if it was off in config.ini
	void (*changed)(void);	// called after the setting is changed, can be NULL
	int lastOn;				// value before it was turned off
};

extern FEATURE gFeatures[];	// the last one has no name

extern void ToggleFeature(FEATURE* feature);

// Features that change the simulation. Replays need to know when they were changed
enum SIM_FEATURES
{
	SIM_FEATURE_FUEL = 1,
	SIM_FEATURE_PHYSICS = 2,
	SIM_FEATURE_WEATHER = 4,

	SIM_FEATURE_DAY_SHIFT = 16,		// minutes of a full day, 0 if the time doesn't change
};

extern void InitSimFeatures(void);
extern void StepSimFeatures(void);

extern int GetStartSimFeatures(void);
extern int GetReplaySimFeatures(void);

extern int SaveSimFeatures(char* replay, char* pt);
extern void LoadSimFeatures(char* replay, char* pt);

#endif // ENABLE_GAME_ENCHANCEMENTS

#endif
