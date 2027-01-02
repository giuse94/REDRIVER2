#ifndef FUEL_H
#define FUEL_H

#ifdef FEAT_FUEL

#define FUEL_REPLAY_MAGIC		0x4C455546	// "FUEL", marks the replays recorded with fuel

extern int gFuelConsumption;	// setting from config.ini
extern int gFuelActive;			// cars use fuel in the current game or replay

extern void InitFuel(void);
extern void InitFuelBar(void);

extern void SetStartCarFuel(CAR_DATA* cp);
extern void SetEnteredCarFuel(CAR_DATA* cp);
extern int GetFuelLevel(CAR_DATA* cp);
extern int GetFuelLevelToSave(CAR_DATA* cp);

extern u_int ProcessFuel(CAR_DATA* cp, u_int pad);

extern int IsFuelBarVisible(void);
extern void DrawFuelBar(void);

#endif // FEAT_FUEL

#endif
