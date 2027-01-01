#include "driver2.h"

#ifdef FEAT_DAY_NIGHT_CYCLE

#include "nighttextures.h"
#include "system.h"
#include "texture.h"
#include "mission.h"
#include "glaunch.h"
#include "ASM/compres.h"

#include <stdlib.h>
#include <SDL_timer.h>

// Day and night are two files of the same city. Their models and roads are nearly identical, while the
// texture pages have the same layout but different pictures. So the city which was loaded stays in use,
// and only its pages are replaced. Both versions are kept in memory, so nothing is read while playing.

#define MAX_CITY_PAGES			128
#define MAX_PAGE_CLUTS			32

#define LUMP_ID_SPOOLINFO		26
#define LUMP_ID_TEXTUREINFO		34
#define LUMP_ID_END				255

// places of the page sizes in the texture lump
#define MAX_PERMANENT_PAGES		16

// a streamed page is a sector with the palettes, then 16 with the picture
#define SPOOLED_PAGE_SECTORS	17
#define MAX_AREA_PAGES			16

struct CITY_PAGE
{
	int numCluts;
	u_short cluts[MAX_PAGE_CLUTS][16];
	u_short pixels[256 * 64];
};

// same as in spool.c, where it's private
struct CITY_AREA
{
	u_short gfx_offset;
	u_short offsets[3];
	u_char model_size;
	u_char pad;
	u_char num_tpages;
	u_char other[5];
};

extern int gContentOverride;
extern int tpage_amount;
extern "C" int g_cdReadDoneFlag;		// PsyCross, the disc is not being read

static CITY_PAGE* cityPages[2][MAX_CITY_PAGES];
static u_char isSpecialPage[MAX_CITY_PAGES];

static int nightLoaded = 0;		// the city file in use
static int nightShown = 0;		// the textures in use

// the minimap puts its tiles in a part of this page
static int overheadPage = -1;
static RECT16 overheadRect;

static int numCityPages = 0;	// loaded in both versions

int AreCityTexturesLoaded(void)
{
	return numCityPages > 0;
}

// the city in use has the textures of the other version
int IsCityReplaced(void)
{
	return nightShown != nightLoaded;
}

// loadsectors returns a bit before the disc stops, and until then
// SetCityType can't find the city and closes the game
static void WaitForDisc(void)
{
	while (!g_cdReadDoneFlag)
	{
		SDL_Delay(1);
	}
}

static char* ReadSectors(int offset, int size)
{
	int numSectors = (size + CDSECTOR_SIZE - 1) / CDSECTOR_SIZE;
	char* data = (char*)malloc(numSectors * CDSECTOR_SIZE);

	if (data)
		loadsectors(data, offset / CDSECTOR_SIZE, numSectors);

	return data;
}

static char* FindLump(char* data, int size, int type)
{
	char* ptr = data + 8;
	char* end = data + size - 8;

	while (ptr < end)
	{
		int lumpType = ((int*)ptr)[0];
		int lumpSize = ((int*)ptr)[1];

		if (lumpType == type)
			return ptr + 8;

		if (lumpType == LUMP_ID_END || lumpSize < 0)
			break;

		ptr += 8 + ((lumpSize + 3) & ~3);
	}

	return NULL;
}

static CITY_PAGE* AddPage(int night, int tpage, char* cluts)
{
	CITY_PAGE* page;
	int numCluts = *(int*)cluts;

	// some areas are not used and have random data
	if (tpage >= MAX_CITY_PAGES || tpage >= tpage_amount || isSpecialPage[tpage] || cityPages[night][tpage] ||
		numCluts != tpage_texamts[tpage] || numCluts > MAX_PAGE_CLUTS)
		return NULL;

	page = (CITY_PAGE*)malloc(sizeof(CITY_PAGE));

	if (!page)
		return NULL;

	page->numCluts = numCluts;
	memcpy((u_char*)page->cluts, (u_char*)cluts + 4, numCluts * 32);

	cityPages[night][tpage] = page;

	return page;
}

static int LoadPermanentPages(int night)
{
	CITY_PAGE* page;
	XYPAIR* sizes;
	XYPAIR* lump = citylumps[GameLevel];
	char *info, *textures, *ptr;
	int i, count, amount;

	info = ReadSectors(lump[CITYLUMP_DATA1].x, lump[CITYLUMP_DATA1].y);
	textures = ReadSectors(lump[CITYLUMP_TPAGE].x, lump[CITYLUMP_TPAGE].y);
	ptr = info && textures ? FindLump(info, lump[CITYLUMP_DATA1].y, LUMP_ID_TEXTUREINFO) : NULL;

	if (!ptr)
	{
		free(info);
		free(textures);
		return 0;
	}

	// skip the list of textures of every page, it's the same by day and by night
	amount = *(int*)ptr;
	ptr += 8 + (amount + 1) * sizeof(TP);

	for (i = 0; i < amount; i++)
		ptr += 4 + *(int*)ptr * sizeof(TEXINF);

	// special cars have the same textures in both, and they are streamed in another way
	count = *(int*)(ptr + 4 + MAX_PERMANENT_PAGES * sizeof(XYPAIR));
	sizes = (XYPAIR*)(ptr + 8 + MAX_PERMANENT_PAGES * sizeof(XYPAIR));

	for (i = 0; i < count; i++)
	{
		if (sizes[i].x >= 0 && sizes[i].x < MAX_CITY_PAGES)
			isSpecialPage[sizes[i].x] = 1;
	}

	count = *(int*)ptr;
	sizes = (XYPAIR*)(ptr + 4);
	ptr = textures;

	for (i = 0; i < count; i++)
	{
		page = AddPage(night, sizes[i].x, ptr);

		if (page)
		{
			decomp_asm((char*)_other_buffer, ptr + 4 + page->numCluts * 32);
			memcpy((u_char*)page->pixels, (u_char*)_other_buffer, sizeof(page->pixels));
		}

		ptr += (sizes[i].y + CDSECTOR_SIZE - 1) & -CDSECTOR_SIZE;
	}

	free(info);
	free(textures);

	return 1;
}

static int LoadSpooledPages(int night)
{
	CITY_PAGE* page;
	CITY_AREA* areas;
	XYPAIR* lump = citylumps[GameLevel];
	u_char* tpages;
	char *info, *textures, *ptr;
	int i, j, numAreas;

	info = ReadSectors(lump[CITYLUMP_DATA2].x, lump[CITYLUMP_DATA2].y);
	ptr = info ? FindLump(info, lump[CITYLUMP_DATA2].y, LUMP_ID_SPOOLINFO) : NULL;

	if (!ptr)
	{
		free(info);
		return 0;
	}

	// size of the biggest area, then music and ambient sounds
	ptr += 4;
	ptr += 4 + *(int*)ptr;

	numAreas = *(int*)ptr;
	areas = (CITY_AREA*)(ptr + 4);
	tpages = (u_char*)(areas + numAreas);

	for (i = 0; i < numAreas; i++, tpages += MAX_AREA_PAGES)
	{
		int count = areas[i].num_tpages;
		int offset = areas[i].gfx_offset * CDSECTOR_SIZE;
		int size = count * SPOOLED_PAGE_SECTORS * CDSECTOR_SIZE;

		if (count == 0 || count > MAX_AREA_PAGES || offset + size > lump[CITYLUMP_SPOOL].y)
			continue;

		textures = ReadSectors(lump[CITYLUMP_SPOOL].x + offset, size);

		if (!textures)
			continue;

		for (j = 0; j < count; j++)
		{
			ptr = textures + j * SPOOLED_PAGE_SECTORS * CDSECTOR_SIZE;
			page = AddPage(night, tpages[j], ptr);

			if (page)
				memcpy((u_char*)page->pixels, (u_char*)ptr + CDSECTOR_SIZE, sizeof(page->pixels));
		}

		free(textures);
	}

	free(info);

	return 1;
}

void FreeCityTextures(void)
{
	int i;

	nightLoaded = nightShown = 0;
	numCityPages = 0;

	for (i = 0; i < MAX_CITY_PAGES; i++)
	{
		free(cityPages[0][i]);
		free(cityPages[1][i]);
		cityPages[0][i] = cityPages[1][i] = NULL;
	}

	ClearMem((char*)isSpecialPage, sizeof(isSpecialPage));
}

// Call it when the city is loaded. Returns 0 if the textures can't be replaced
int LoadCityTextures(void)
{
	TEXTURE_DETAILS details;
	CITYTYPE loadedType;
	int i, night, loaded, count;

	FreeCityTextures();

	loadedType = GetCityType();
	nightLoaded = nightShown = loadedType == CITYTYPE_NIGHT;
	loaded = 1;

	// the city in use is the last one, so nothing else has to be restored
	for (i = 0; i < 2; i++)
	{
		night = i ? nightLoaded : !nightLoaded;

		WaitForDisc();
		SetCityType(night ? CITYTYPE_NIGHT : CITYTYPE_DAY);

		loaded = loaded && LoadPermanentPages(night) && LoadSpooledPages(night);
	}

	WaitForDisc();

	count = 0;

	// a page can't change if one of the versions is missing
	for (i = 0; i < MAX_CITY_PAGES; i++)
	{
		if (loaded && cityPages[0][i] && cityPages[1][i])
		{
			count++;
			continue;
		}

		free(cityPages[0][i]);
		free(cityPages[1][i]);
		cityPages[0][i] = cityPages[1][i] = NULL;
	}

	printInfo("Day and night: %d texture pages\n", count);

	GetTextureDetails("OVERHEAD", &details);

	overheadPage = details.texture_page;
	overheadRect.x = ((details.tpageid & 15) << 6) + details.coords.u0 / 4;
	overheadRect.y = ((details.tpageid & 16) << 4) + details.coords.v0;
	overheadRect.w = 32;
	overheadRect.h = 128;

	numCityPages = count;

	return count > 0;
}

static void UploadPage(int tpage)
{
	u_short overhead[32 * 128];
	CITY_PAGE* page;
	RECT16 rect;
	int i, clut, pos;

	page = cityPages[nightShown][tpage];

	if (!page)
		return;

	if (tpage == overheadPage)
		StoreImage(&overheadRect, (u_long*)overhead);

	pos = texture_pages[tpage];

	setRECT(&rect, (pos & 15) << 6, (pos & 16) << 4, 64, 256);
	LoadImage(&rect, (u_long*)page->pixels);

	if (tpage == overheadPage)
		LoadImage(&overheadRect, (u_long*)overhead);

	for (i = 0; i < page->numCluts; i++)
	{
		clut = texture_cluts[tpage][i];

		setRECT(&rect, (clut & 63) << 4, clut >> 6, 16, 1);
		LoadImage(&rect, (u_long*)page->cluts[i]);
	}
}

// replaces all the pages in VRAM
void SetCityTextures(int night)
{
	int slot, tpage;

	nightShown = night;

	for (slot = 0; slot < 19; slot++)
	{
		tpage = tpageslots[slot];

		// a streamed page can be in an old slot too, where it's not used anymore
		if (tpage >= MAX_CITY_PAGES || slot >= slotsused && tpageloaded[tpage] != slot + 1)
			continue;

		UploadPage(tpage);

		if (gContentOverride)
			LoadTPageFromTIMs(tpage);
	}

	DrawSync(0);
}

// the page comes from the city in use, which could be the wrong version
void UpdateSpooledTexture(int tpage)
{
	if (IsCityReplaced() && tpage < MAX_CITY_PAGES)
		UploadPage(tpage);
}

#endif // FEAT_DAY_NIGHT_CYCLE
