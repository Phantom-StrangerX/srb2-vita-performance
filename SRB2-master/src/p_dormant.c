// SONIC ROBO BLAST 2
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for details.
//-----------------------------------------------------------------------------
#include <stdlib.h>
#include <string.h>
#include "doomstat.h"
#include "g_game.h"
#include "g_demo.h"
#include "p_local.h"
#include "p_setup.h"
#include "p_dormant.h"
#include "console.h"

#define DORMANT_ASLEEP 1u
#define DORMANT_DIRTY 2u
#define DORMANT_REFRESH 4u
#define DORMANT_WAKE 8u

boolean p_dormant_active, p_dormant_used;
static boolean dormant_requested, dormant_forced;
static UINT64 dormant_checks, dormant_skips, dormant_wakes, dormant_refreshes, dormant_clips;
static void DormantChanged(void);
static CV_PossibleValue_t dormant_distance[] = {{512, "MIN"}, {16384, "MAX"}, {0, NULL}};
#ifdef __vita__
#define DORMANT_DEFAULT "On"
#else
#define DORMANT_DEFAULT "Off"
#endif
static consvar_t cv_dormant = CVAR_INIT("vitadormant", DORMANT_DEFAULT,
	CV_SAVE|CV_CALL, CV_OnOff, DormantChanged);
static consvar_t cv_dormantdist = CVAR_INIT("dormantdist", "1024",
	CV_SAVE, dormant_distance, NULL);
// Static (non-timed) spikes and stalagmites are solid, which normally keeps
// them awake forever. They never move or think on their own, so they may sleep
// too: they stay in the blockmap, so anything that bumps into them still
// collides and wakes them (PIT_CheckThing calls P_DormantTouch).
static consvar_t cv_dormantspikes = CVAR_INIT("vitadormantspikes", "On",
	CV_SAVE, CV_OnOff, NULL);
// Skip the repeated real pass of moving sectors for uncrushable things.
static consvar_t cv_sectorskip = CVAR_INIT("vitasectorskip", "On",
	CV_SAVE, CV_OnOff, NULL);

// Big mines: skip relinking on bob, and skip Z movement/collision checks
// while idle and far from every player (they only notice players at 224).
static consvar_t cv_minefast = CVAR_INIT("vitaminefast", "On",
	CV_SAVE, CV_OnOff, NULL);
#define MINE_FAR_DIST (1024*FRACUNIT)

static boolean DormantBlocked(void);
boolean P_MineFastActive(void)
{
	return cv_minefast.value && !DormantBlocked();
}

boolean P_MineFar(mobj_t *mo)
{
	INT32 i;
	INT64 reach;
	if (!P_MineFastActive())
		return false;
	if (mo->momx || mo->momy || mo->momz || mo->scale != mo->destscale
		|| mo->state != &states[S_BIGMINE_IDLE] || mo->health <= 0)
		return false;
	reach = (INT64)FixedMul(MINE_FAR_DIST, max(FRACUNIT, mo->scale)) + mo->radius;
	for (i = 0; i < MAXPLAYERS; ++i)
	{
		mobj_t *pmo;
		if (!playeringame[i])
			continue;
		pmo = players[i].mo;
		if (!pmo || P_MobjWasRemoved(pmo))
			return false; // be safe while a player respawns
		if (llabs((INT64)mo->x - pmo->x) <= reach + pmo->radius
			&& llabs((INT64)mo->y - pmo->y) <= reach + pmo->radius)
			return false;
	}
	return true;
}

// Spikes riding moving floors: see P_SceneryThinker.
static consvar_t cv_spikeride = CVAR_INIT("vitaspikeride", "On",
	CV_SAVE, CV_OnOff, NULL);

static boolean NoPlayerNear(mobj_t *mo, fixed_t dist)
{
	INT32 i;
	INT64 reach = (INT64)FixedMul(dist, max(FRACUNIT, mo->scale)) + mo->radius;
	for (i = 0; i < MAXPLAYERS; ++i)
	{
		mobj_t *pmo;
		if (!playeringame[i])
			continue;
		pmo = players[i].mo;
		if (!pmo || P_MobjWasRemoved(pmo))
			return false;
		if (llabs((INT64)mo->x - pmo->x) <= reach + pmo->radius
			&& llabs((INT64)mo->y - pmo->y) <= reach + pmo->radius)
			return false;
	}
	return true;
}

boolean P_SpikeRide(mobj_t *mo)
{
	if (mo->type != MT_SPIKE || !(mo->flags & MF_SCENERY) || !(mo->flags & MF_SOLID))
		return false;
	if (!cv_spikeride.value || DormantBlocked())
		return false;
	if (mo->eflags & MFE_ONGROUND)
		return false; // already resting: the normal path is cheap
	if (mo->momx || mo->momy || mo->momz || (mo->flags & MF_NOGRAVITY))
		return false;
	if (mo->eflags & MFE_VERTICALFLIP)
	{
		if (mo->z + mo->height != mo->ceilingz)
			return false;
	}
	else if (mo->z != mo->floorz)
		return false;
	if (P_IsObjectInGoop(mo))
		return false;
	return NoPlayerNear(mo, 1024*FRACUNIT);
}

// The Vita's CPU can't keep up with levels full of spikes and mines. Leave
// some out at level load, in every level: vitathinspikes is how many of every
// three to remove (0 = none, 1 = a third, 2 = two thirds). Single player
// only: netplay and demos must match the PC game exactly.
static CV_PossibleValue_t thin_thirds[] = {{0, "MIN"}, {2, "MAX"}, {0, NULL}};
static consvar_t cv_thinout = CVAR_INIT("vitathinspikes", "2",
	CV_SAVE, thin_thirds, NULL);

boolean P_ThinOutMapThing(mapthing_t *mthing, mobjtype_t type)
{
	size_t idx;
	if (type != MT_SPIKE && type != MT_BIGMINE)
		return false;
	if (!cv_thinout.value || DormantBlocked() || !mapthings)
		return false;
	if (mthing < mapthings || mthing >= mapthings + nummapthings)
		return false;
	idx = (size_t)(mthing - mapthings);
	if (cv_thinout.value >= 2)
		return (idx % 3) != 0; // keep one of every three
	return (idx % 3) == 2;     // drop one of every three
}

// Crushclaws look for players every tic while they have no target, and in
// complex levels that sight check is expensive. Looking every 4th tic delays
// their reaction by at most 3 tics (under a tenth of a second).
static consvar_t cv_aithrottle = CVAR_INIT("vitaaithrottle", "On",
	CV_SAVE, CV_OnOff, NULL);

boolean P_CrushclawLookNow(mobj_t *crab)
{
	if (!cv_aithrottle.value || DormantBlocked())
		return true;
	return ((leveltime + ((size_t)crab >> 6)) & 3) == 0;
}

// Group A (on): flag segments, monitor sparkles and invisible minecart-track
// markers can't touch anything and ignore floor height, yet run a collision
// check every tic whose only result is a floorz/ceilingz they never use.
static consvar_t cv_decorskip = CVAR_INIT("vitadecorskip", "On",
	CV_SAVE, CV_OnOff, NULL);

boolean P_DecorSkipCheck(mobj_t *mo)
{
	if (!cv_decorskip.value || DormantBlocked())
		return false;
	switch (mo->type)
	{
		case MT_WAVINGFLAGSEG1:
		case MT_WAVINGFLAGSEG2:
		case MT_BOXSPARKLE:
		case MT_TUBEWAYPOINT:
			return true;
		default:
			return false;
	}
}

// Group B (off by default): Egg Guards look for players every 4th tic.
static consvar_t cv_guardthrottle = CVAR_INIT("vitaguardthrottle", "Off",
	CV_SAVE, CV_OnOff, NULL);

boolean P_GuardLookNow(mobj_t *mo)
{
	if (!cv_guardthrottle.value || DormantBlocked())
		return true;
	return ((leveltime + ((size_t)mo >> 6)) & 3) == 0;
}

// Group B (off by default): flame jet fire far from every player just flies
// in a straight line without collision checks.
static consvar_t cv_flamefar = CVAR_INIT("vitaflamefar", "Off",
	CV_SAVE, CV_OnOff, NULL);

boolean P_FlameFar(mobj_t *mo)
{
	if (!cv_flamefar.value || DormantBlocked() || mo->type != MT_FLAMEJETFLAMEB)
		return false;
	return NoPlayerNear(mo, 2048*FRACUNIT);
}

boolean P_SectorSkipActive(void)
{
	return cv_sectorskip.value && !DormantBlocked();
}

// Group B (off by default): TNT barrels are pushable, so they never sleep and
// run pushable physics every tic. Let idle ones far from players sleep; a
// touch, damage or a moving sector wakes them.
static consvar_t cv_barrelsleep = CVAR_INIT("vitabarrelsleep", "Off",
	CV_SAVE, CV_OnOff, NULL);

static boolean DormantBarrelOK(mobj_t *mo)
{
	return cv_barrelsleep.value && mo->type == MT_TNTBARREL;
}

static boolean DormantStaticSolid(mobj_t *mo)
{
	if (!cv_dormantspikes.value)
		return false;
	switch (mo->type)
	{
		case MT_SPIKE:
		case MT_WALLSPIKE:
		case MT_DSZSTALAGMITE:
		case MT_DSZ2STALAGMITE:
			// Pop-up spikes lose MF_SCENERY at spawn and run on a timer; their
			// rhythm is visible, so they always stay awake.
			return (mo->flags & MF_SCENERY) != 0;
		default:
			return false;
	}
}

static boolean DormantBlocked(void)
{
	return netgame || multiplayer || demorecording || demoplayback || metalrecording || metalplayback;
}
void P_DormantUpdate(void)
{
	boolean blocked = DormantBlocked();
	if (blocked && dormant_requested)
	{
		if (!dormant_forced)
			CONS_Printf("Dormant objects forced Off for multiplayer and demos. Single-player mode changes simulation.\n");
		if (cv_dormant.value) CV_StealthSet(&cv_dormant, "Off");
		dormant_forced = true;
	}
	else if (!blocked && dormant_forced)
	{
		CV_StealthSet(&cv_dormant, dormant_requested ? "On" : "Off");
		dormant_forced = false;
	}
	p_dormant_active = !blocked && dormant_requested && cv_dormant.value
		&& gamestate == GS_LEVEL && !levelloading;
}
static void DormantChanged(void)
{
	dormant_requested = cv_dormant.value != 0;
	dormant_forced = false;
	P_DormantUpdate();
}
void P_DormantInit(void)
{
	CV_RegisterVar(&cv_dormant);
	CV_RegisterVar(&cv_dormantdist);
	CV_RegisterVar(&cv_dormantspikes);
	CV_RegisterVar(&cv_sectorskip);
	CV_RegisterVar(&cv_minefast);
	CV_RegisterVar(&cv_spikeride);
	CV_RegisterVar(&cv_thinout);
	CV_RegisterVar(&cv_aithrottle);
	CV_RegisterVar(&cv_barrelsleep);
	CV_RegisterVar(&cv_decorskip);
	CV_RegisterVar(&cv_guardthrottle);
	CV_RegisterVar(&cv_flamefar);
}
void P_DormantResetStats(void)
{
	dormant_checks = dormant_skips = dormant_wakes = dormant_refreshes = dormant_clips = 0;
}
void P_DormantReset(void)
{
	p_dormant_active = p_dormant_used = false;
	P_DormantResetStats();
}
void P_DormantTouch(mobj_t *mo)
{
	if (!mo || (!p_dormant_active && !p_dormant_used) || levelloading) return;
	if (mo->dormant_flags & DORMANT_ASLEEP) dormant_wakes++;
	if (mo->dormant_flags & (DORMANT_ASLEEP|DORMANT_DIRTY)) mo->dormant_flags |= DORMANT_WAKE;
	mo->dormant_flags &= ~DORMANT_ASLEEP;
	mo->dormant_touch = leveltime;
}
mobj_t *P_DormantLua(mobj_t *mo)
{
	P_DormantTouch(mo);
	return mo;
}
static boolean DormantNear(mobj_t *mo, mobj_t *view)
{
	INT64 scale, reach;
	if (!view || P_MobjWasRemoved(view)) return false;
	scale = max(FRACUNIT, max(mo->scale, view->scale));
	reach = (INT64)cv_dormantdist.value * scale + mo->radius + view->radius;
	return llabs((INT64)mo->x - view->x) <= reach && llabs((INT64)mo->y - view->y) <= reach;
}
static boolean DormantEligible(mobj_t *mo)
{
	INT32 i;
	INT64 reach;
	mobj_t *refs[5];
	if (!p_dormant_active || DormantBlocked() || leveltime < TICRATE
		|| mo->thinker.removing || mo->player || mo->health <= 0 || mo->fuse
		|| mo->momx || mo->momy || mo->momz || mo->scale != mo->destscale
		|| mo->type >= MT_FIRSTFREESLOT || mo->dormant_touch == leveltime
		|| (mo->dormant_flags & DORMANT_WAKE)
		|| (mo->flags & (MF_ENEMY|MF_BOSS|MF_MISSILE|MF_SPRING))
		|| ((mo->flags & MF_PUSHABLE) && !DormantBarrelOK(mo))
		|| ((mo->flags & MF_SOLID) && !DormantStaticSolid(mo) && !DormantBarrelOK(mo))
		|| ((mo->info->flags & MF_PUSHABLE) && !DormantBarrelOK(mo))
		|| LUA_DormantHook(mo->type)) return false;
	refs[0] = mo->target; refs[1] = mo->tracer; refs[2] = mo->hnext;
	refs[3] = mo->hprev; refs[4] = mo->dontdrawforviewmobj;
	for (i = 0; i < 5; ++i)
		if (refs[i] && (P_MobjWasRemoved(refs[i]) || refs[i]->thinker.removing || refs[i]->player)) return false;
	for (i = 0; i < MAXPLAYERS; ++i)
		if (playeringame[i] && (DormantNear(mo, players[i].mo)
			|| (players[i].awayviewtics && DormantNear(mo, players[i].awayviewmobj)))) return false;
	reach = (INT64)cv_dormantdist.value * max(FRACUNIT, mo->scale) + mo->radius;
	if (camera.chase && llabs((INT64)mo->x - camera.x) <= reach
		&& llabs((INT64)mo->y - camera.y) <= reach) return false;
	if (splitscreen && camera2.chase && llabs((INT64)mo->x - camera2.x) <= reach
		&& llabs((INT64)mo->y - camera2.y) <= reach) return false;
	return true;
}
boolean P_DormantSkip(mobj_t *mo)
{
	if (p_dormant_active) dormant_checks++;
	if (DormantEligible(mo))
	{
		mo->dormant_flags |= DORMANT_ASLEEP|DORMANT_DIRTY;
		p_dormant_used = true;
		dormant_skips++;
		return true;
	}
	P_DormantTouch(mo);
	if ((mo->dormant_flags & DORMANT_DIRTY) && !(mo->dormant_flags & DORMANT_REFRESH))
	{
		mo->dormant_flags = DORMANT_REFRESH;
		dormant_refreshes++;
		P_DormantRefresh(mo);
		mo->dormant_flags = 0;
		if (P_MobjWasRemoved(mo)) return true;
	}
	mo->dormant_flags &= ~DORMANT_WAKE;
	return false;
}
boolean P_DormantClip(mobj_t *mo)
{
	if (p_dormant_active && !(mo->flags & MF_PUSHABLE)
		&& (mo->dormant_flags & DORMANT_ASLEEP) && DormantEligible(mo))
	{
		mo->dormant_flags |= DORMANT_DIRTY;
		dormant_clips++;
		return true;
	}
	P_DormantTouch(mo);
	return false;
}
void P_DormantReport(FILE *out)
{
	if (!out) out = stdout;
	fprintf(out, "Dormancy|map=MAP%02d|active=%u|distance=%d|checks=%llu|skipped=%llu|wakes=%llu|refreshes=%llu|clipping_skipped=%llu\n",
		gamemap, (unsigned)p_dormant_active, cv_dormantdist.value,
		(unsigned long long)dormant_checks, (unsigned long long)dormant_skips,
		(unsigned long long)dormant_wakes, (unsigned long long)dormant_refreshes,
		(unsigned long long)dormant_clips);
	fflush(out);
}
