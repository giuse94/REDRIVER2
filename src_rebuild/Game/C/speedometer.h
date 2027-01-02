#ifndef SPEEDOMETER_H
#define SPEEDOMETER_H

#ifdef FEAT_SPEEDOMETER

extern int gSpeedometer;		// setting from config.ini: 0 = off, 1 = km/h, 2 = mph

extern int GetSpeedometerTop(void);
extern void DrawSpeedometer(void);

#endif // FEAT_SPEEDOMETER

#endif
