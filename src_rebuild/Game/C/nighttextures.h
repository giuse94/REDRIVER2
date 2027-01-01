#ifndef NIGHTTEXTURES_H
#define NIGHTTEXTURES_H

#ifdef FEAT_DAY_NIGHT_CYCLE

extern int LoadCityTextures(void);
extern void FreeCityTextures(void);
extern int AreCityTexturesLoaded(void);

extern void SetCityTextures(int night);
extern void UpdateSpooledTexture(int tpage);
extern int IsCityReplaced(void);

#endif // FEAT_DAY_NIGHT_CYCLE

#endif
