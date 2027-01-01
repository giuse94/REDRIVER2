#ifndef NAVSHORTCUTS_H
#define NAVSHORTCUTS_H

#ifdef FEAT_NAVIGATOR

#include "navgraph.h"

extern NAV_SHORTCUT navShortcuts[NAV_MAX_SHORTCUTS];
extern int navNumShortcuts;
extern NAV_SHORTCUT_POINT* navShortcutPoints;

extern void NavigatorLoadShortcuts(void);	// call it when the level is loaded
extern int AreShortcutsMissing(void);		// they are needed, but the level was loaded without them

#endif // FEAT_NAVIGATOR

#endif
