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
#include "r_main.h"
#include "r_state.h"
#include <math.h>

// Zone state (defined with the zone code below).
static consvar_t cv_zones, cv_zoneradius, cv_zonelog, cv_zonesections;
static INT32 zone_sections = 3;
static boolean zone_built, zone_ok, zone_on;
static INT32 zone_npts, zone_player;
static tic_t zone_announce;
static UINT32 zone_hard_now, zone_hard_last;
static UINT64 zone_hard_total, zone_tics;

#define DORMANT_ASLEEP 1u
#define DORMANT_DIRTY 2u
#define DORMANT_REFRESH 4u
#define DORMANT_WAKE 8u
#define DORMANT_RODE 16u // followed its platform without a full check: see P_SpikeRideFar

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
	CV_CALL, CV_OnOff, DormantChanged);
// Not called dormantdist any more: 0.5.1 saved its 4096 in every config.
static consvar_t cv_dormantdist = CVAR_INIT("vitasleepdist", "1024",
	0, dormant_distance, NULL);
// Static (non-timed) spikes and stalagmites are solid, which normally keeps
// them awake forever. They never move or think on their own, so they may sleep
// too: they stay in the blockmap, so anything that bumps into them still
// collides and wakes them (PIT_CheckThing calls P_DormantTouch).
static consvar_t cv_dormantspikes = CVAR_INIT("vitadormantspikes", "On",
	0, CV_OnOff, NULL);
// Skip the repeated real pass of moving sectors for uncrushable things.
static consvar_t cv_sectorskip = CVAR_INIT("vitasectorskip", "On",
	0, CV_OnOff, NULL);

// Big mines: skip relinking on bob, and skip Z movement/collision checks
// while idle and far from every player (they only notice players at 224).
static consvar_t cv_minefast = CVAR_INIT("vitaminefast", "On",
	0, CV_OnOff, NULL);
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
	0, CV_OnOff, NULL);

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

// Crushclaws look for players every tic while they have no target, and in
// complex levels that sight check is expensive. Looking every 4th tic delays
// their reaction by at most 3 tics (under a tenth of a second).
static consvar_t cv_aithrottle = CVAR_INIT("vitaaithrottle", "On",
	0, CV_OnOff, NULL);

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
	0, CV_OnOff, NULL);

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
		// Hangs from the ceiling, never moves and can't touch anything: only
		// the lava it drops does, and that keeps all its checks.
		// Its first checks do count: they settle how high it hangs.
		case MT_LAVAFALL:
		// Invisible marker Pterabytes circle around; passes through objects.
		case MT_PTERABYTEWAYPOINT:
			return leveltime > 2*TICRATE;
		// These only ever move up and down here, and the one thing their check
		// can touch is a player. Their movement and timing go on as usual.
		case MT_PUMA:
		case MT_PYREFLY:
			return leveltime > 2*TICRATE && NoPlayerNear(mo, 1024*FRACUNIT);
		default:
			return false;
	}
}

// Group B (off by default): Egg Guards look for players every 4th tic.
static consvar_t cv_guardthrottle = CVAR_INIT("vitaguardthrottle", "Off",
	0, CV_OnOff, NULL);

boolean P_GuardLookNow(mobj_t *mo)
{
	if (!cv_guardthrottle.value || DormantBlocked())
		return true;
	return ((leveltime + ((size_t)mo >> 6)) & 3) == 0;
}

// Lavafalls far from every player: see P_LavafallWait.
static consvar_t cv_farfire = CVAR_INIT("vitafarfire", "On",
	0, CV_OnOff, NULL);

// Off by default: needs a playtest. Motionless springs, flame holders, spikes
// and scenery hanging in the air redo a full collision check every tic. Far
// from every player, do it every 8th tic instead.
static consvar_t cv_staticfar = CVAR_INIT("vitastaticfar", "Off", 0, CV_OnOff, NULL);
boolean P_StaticFar(mobj_t *mo)
{
	if (!cv_staticfar.value || !((leveltime + ((size_t)mo >> 6)) & 7) || DormantBlocked())
		return false;
	if (mo->momx || mo->momy || mo->momz || mo->player || mo->fuse || mo->health <= 0
		|| mo->scale != mo->destscale || mo->type >= MT_FIRSTFREESLOT
		|| (mo->flags & (MF_ENEMY|MF_BOSS|MF_MISSILE|MF_PUSHABLE|MF_BOXICON))
		|| (mo->info->flags & MF_PUSHABLE))
		return false;
	if (!(mo->flags & (MF_SPRING|MF_SCENERY)) && mo->type != MT_FLAMEHOLDER && mo->type != MT_SPIKE)
		return false;
	if (!(mo->flags & MF_NOGRAVITY)
		&& ((mo->eflags & MFE_VERTICALFLIP) ? mo->z + mo->height != mo->ceilingz : mo->z != mo->floorz))
		return false; // about to fall
	return NoPlayerNear(mo, 1024*FRACUNIT);
}

// Lavafalls only do anything when a player is within 3200 (A_LavafallRocks,
// A_LavafallLava); further off all that changes is their timers. All three of
// their states repeat themselves, so counting down keeps the exact rhythm. The
// tic that moves them on to the next state takes the normal path.
boolean P_LavafallWait(mobj_t *mo)
{
	INT32 i;
	if (mo->type != MT_LAVAFALL || !cv_farfire.value || DormantBlocked() || mo->fuse <= 1
		|| leveltime <= 2*TICRATE
		|| mo->momx || mo->momy || mo->momz || mo->scale != mo->destscale || mo->tics < 1
		|| mo->state < &states[S_LAVAFALL_DORMANT] || mo->state > &states[S_LAVAFALL_SHOOT]
		|| mo->state->nextstate != (statenum_t)(mo->state - states) || mo->state->tics < 1
		|| LUA_DormantHook(mo->type))
		return false;
	// Exactly the actions' own test, down to overflowing on very wide levels
	for (i = 0; i < MAXPLAYERS; ++i)
		if (playeringame[i] && players[i].mo
			&& P_AproxDistance(mo->x - players[i].mo->x, mo->y - players[i].mo->y) < mo->info->speed)
			return false;
	mo->fuse--;
	if (--mo->tics < 1)
		mo->tics = mo->state->tics;
	return true;
}

#define SPIKE_FAR (1024*FRACUNIT)

// Pop-up spikes between two moves: all that happens each tic is their timer
// counting down. Do just that. The tic that moves them, and the moving frames
// themselves, take the normal path, so the rhythm is exactly the same.
static consvar_t cv_spikewait = CVAR_INIT("vitaspikewait", "On", 0, CV_OnOff, NULL);
boolean P_PopSpikeWait(mobj_t *mo)
{
	if ((mo->type != MT_SPIKE && mo->type != MT_WALLSPIKE) || !cv_spikewait.value
		|| mo->fuse <= 1 || mo->tics != -1 || (mo->flags & (MF_SCENERY|MF_NOTHINK|MF_PUSHABLE))
		|| mo->health <= 0 || mo->momx || mo->momy || mo->momz
		|| mo->scale != mo->destscale || leveltime <= 2*TICRATE
		|| (mo->dormant_flags & ~DORMANT_RODE) || mo->zone_flags || mo->target || mo->tracer || mo->hnext || mo->hprev
		|| mo->dontdrawforviewmobj || (mo->flags2 & (MF2_SKULLFLY|MF2_FIRING))
		|| (mo->eflags & (MFE_PUSHED|MFE_SPRUNG|MFE_JUSTHITFLOOR|MFE_TRACERANGLE)) || mo->pmomz
		|| !mo->subsector || (mo->subsector->sector->flags & MSF_TRIGGERLINE_MOBJ)
		|| DormantBlocked() || LUA_DormantHook(mo->type))
		return false;
	// Resting on its floor or ceiling, the normal path has nothing to check.
	// Otherwise it looks for things touching it, which only matters near players.
	if (!(mo->eflags & MFE_ONGROUND)
		|| ((mo->eflags & MFE_VERTICALFLIP) ? mo->z + mo->height != mo->ceilingz : mo->z != mo->floorz)
		|| P_IsObjectInGoop(mo))
	{
		if (!(mo->flags & MF_NOGRAVITY)
			&& ((mo->eflags & MFE_VERTICALFLIP) ? mo->z + mo->height != mo->ceilingz : mo->z != mo->floorz))
			return false; // it may be falling
		if (!NoPlayerNear(mo, SPIKE_FAR))
			return false;
	}
	if ((mo->dormant_flags & DORMANT_RODE) && !NoPlayerNear(mo, SPIKE_FAR))
		return false; // the normal path gives it a full check first
	mo->fuse--;
	return true;
}

// Spikes resting on a moving platform, far from every player. Each move gave
// every one of them a full collision check, which also counted as a touch, so
// they never slept. All that comes of it is that they follow the platform: do
// just that. The full check is made up for when a player gets near.
static consvar_t cv_spikefar = CVAR_INIT("vitaspikefar", "On", 0, CV_OnOff, NULL);
static boolean P_SpikeRideFar(mobj_t *mo)
{
	const boolean flip = (mo->eflags & MFE_VERTICALFLIP) != 0;
	const sector_t *sec;
	ffloor_t *rover;
	fixed_t z;

	if (mo->type != MT_SPIKE || !cv_spikefar.value || !p_dormant_active || leveltime <= 2*TICRATE
		|| (mo->flags & (MF_NOCLIPHEIGHT|MF_NOBLOCKMAP|MF_NOGRAVITY)) || mo->health <= 0
		|| mo->momx || mo->momy || mo->momz || mo->scale != mo->destscale || !mo->subsector
		|| (mo->dormant_flags & (DORMANT_WAKE|DORMANT_DIRTY|DORMANT_REFRESH)) || DormantBlocked())
		return false;
	rover = flip ? mo->ceilingrover : mo->floorrover;
	if (!rover || (rover->fofflags & (FOF_EXISTS|FOF_SOLID)) != (FOF_EXISTS|FOF_SOLID)
		|| (rover->fofflags & (FOF_SWIMMABLE|FOF_GOOWATER|FOF_QUICKSAND))
		|| (flip ? *rover->b_slope : *rover->t_slope)
		|| (flip ? mo->z + mo->height != mo->ceilingz : mo->z != mo->floorz))
		return false;
	sec = mo->subsector->sector;
	if (flip ? (sec->c_slope || *rover->bottomheight > sec->ceilingheight)
		: (sec->f_slope || *rover->topheight < sec->floorheight))
		return false; // the platform went into the level's own floor or ceiling
	if (!NoPlayerNear(mo, SPIKE_FAR))
		return false;
	if (flip)
	{
		z = *rover->bottomheight;
		mo->ceilingz = z;
		mo->z = z - mo->height;
	}
	else
		mo->z = mo->floorz = *rover->topheight;
	mo->dormant_flags |= DORMANT_RODE;
	return true;
}

// Options > Video Options > Level: leave out some spikes or enemies when a
// level loads, to help the frame rate. Full (the default) is the real level.
// In quarters. Bosses, mines (some open walls), spring shells (some are needed
// to get up) and anything the level refers to by tag always stay.
static CV_PossibleValue_t amount_cons[] = {{1, "25%"}, {2, "50%"}, {3, "75%"}, {4, "Full"}, {0, NULL}};
consvar_t cv_enemyamount = CVAR_INIT("vitaenemies", "Full", CV_SAVE, amount_cons, NULL); // also in m_menu.c
consvar_t cv_spikeamount = CVAR_INIT("vitaspikes", "Full", CV_SAVE, amount_cons, NULL); // also in m_menu.c
boolean P_LeaveOutMapThing(const mapthing_t *mthing, mobjtype_t type)
{
	INT32 quarters;

	if (type == MT_BIGMINE || type == MT_SPRINGSHELL || type == MT_YELLOWSHELL || type == MT_ROSY)
		return false; // enemies to the game, but levels rely on them (and Amy is a friend)
	if (type == MT_SPIKE || type == MT_WALLSPIKE)
		quarters = cv_spikeamount.value;
	else if (type < MT_FIRSTFREESLOT && (mobjinfo[type].flags & (MF_ENEMY|MF_BOSS)) == MF_ENEMY)
		quarters = cv_enemyamount.value;
	else
		return false;

	if (quarters >= 4 || DormantBlocked() || modeattacking || (maptol & TOL_NIGHTS) || G_IsSpecialStage(gamemap)
		|| Tag_FGet(&mthing->tags)
		|| mthing < mapthings || mthing >= mapthings + nummapthings)
		return false;
	// Spreads the gaps evenly, and always picks the same ones in a level
	return (INT32)(((UINT32)(mthing - mapthings) * 2654435769u) >> 30) >= quarters;
}

// 3D models: queue their drawing on the render thread instead of making the
// game wait for it (no visual change). Off = old behaviour.
static consvar_t cv_modelqueue = CVAR_INIT("vitamodelqueue", "On", 0, CV_OnOff, NULL);
// Rain and snow drawn in groups. Off = old behaviour.
static consvar_t cv_rainbatch = CVAR_INIT("vitarainbatch", "On", 0, CV_OnOff, NULL);
boolean P_RainBatchOn(void)
{
	return cv_rainbatch.value != 0;
}

boolean P_ModelQueueOn(void)
{
	return cv_modelqueue.value != 0;
}

boolean P_SectorSkipActive(void)
{
	return cv_sectorskip.value && !DormantBlocked();
}

// Group B (off by default): TNT barrels are pushable, so they never sleep and
// run pushable physics every tic. Let idle ones far from players sleep; a
// touch, damage or a moving sector wakes them.
static consvar_t cv_barrelsleep = CVAR_INIT("vitabarrelsleep", "Off",
	0, CV_OnOff, NULL);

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
static void ZoneUpdate(void);
void (*P_TicHook)(void) = NULL;
void P_DormantTic(void)
{
	if (P_TicHook)
	{
		void (*hook)(void) = P_TicHook;
		P_TicHook = NULL;
		hook();
	}
	P_DormantUpdate();
	ZoneUpdate();
}
static void DormantChanged(void)
{
	dormant_requested = cv_dormant.value != 0;
	dormant_forced = false;
	P_DormantUpdate();
}
static consvar_t cv_fastskip, cv_zonelevel;
extern consvar_t cv_chasesleep; // also in m_menu.c
void P_DormantInit(void)
{
	CV_RegisterVar(&cv_fastskip);
	CV_RegisterVar(&cv_dormant);
	CV_RegisterVar(&cv_dormantdist);
	CV_RegisterVar(&cv_dormantspikes);
	CV_RegisterVar(&cv_sectorskip);
	CV_RegisterVar(&cv_minefast);
	CV_RegisterVar(&cv_spikeride);
	CV_RegisterVar(&cv_aithrottle);
	CV_RegisterVar(&cv_barrelsleep);
	CV_RegisterVar(&cv_decorskip);
	CV_RegisterVar(&cv_guardthrottle);
	{
		extern consvar_t cv_sonicstop; // p_user.c
		CV_RegisterVar(&cv_sonicstop);
	}
	CV_RegisterVar(&cv_farfire);
	CV_RegisterVar(&cv_spikewait);
	CV_RegisterVar(&cv_spikefar);
	CV_RegisterVar(&cv_enemyamount);
	CV_RegisterVar(&cv_spikeamount);
	CV_RegisterVar(&cv_staticfar);
	CV_RegisterVar(&cv_zones);
	CV_RegisterVar(&cv_zonelevel);
	CV_RegisterVar(&cv_chasesleep);
	CV_RegisterVar(&cv_modelqueue);
	CV_RegisterVar(&cv_rainbatch);
	CV_RegisterVar(&cv_zoneradius);
	CV_RegisterVar(&cv_zonelog);
	CV_RegisterVar(&cv_zonesections);
}
// Every setting below is a speed up that is meant to be on (or a size that goes
// with it), and none is in a menu. They used to be saved: quitting around a
// title screen demo, which forces sleeping off, saved it as off for good, and
// configs from early builds kept section sleep off. So they are not saved any
// more, and what an old config.cfg says about them is undone here. The console
// and autoexec.cfg, which runs later, still work.
void P_DormantAfterConfig(void)
{
	static const char *const names[] = {
		"vitadormant",
		"vitasleepdist",
		"vitadormantspikes",
		"vitasectorskip",
		"vitaminefast",
		"vitaspikeride",
		"vitaaithrottle",
		"vitadecorskip",
		"vitaguardthrottle",
		"vitafarfire",
		"vitastaticfar",
		"vitaspikewait",
		"vitaspikefar",
		"vitamodelqueue",
		"vitarainbatch",
		"vitabarrelsleep",
		"vitazones",
		"vitazoneradius",
		"vitazonesections",
		"vitazonelevel",
		"vitafastskip",
		"vitapreload",
	};
	size_t i;

	for (i = 0; i < sizeof names / sizeof *names; i++)
	{
		consvar_t *cv = CV_FindVar(names[i]);
		if (cv && stricmp(cv->string, cv->defaultvalue))
		{
			CONS_Printf("%s: \"%s\" from the old config ignored\n", cv->name, cv->string);
			CV_Set(cv, cv->defaultvalue);
		}
	}
}
void P_DormantResetStats(void)
{
	dormant_checks = dormant_skips = dormant_wakes = dormant_refreshes = dormant_clips = 0;
	zone_hard_total = zone_tics = 0;
}
void P_DormantReset(void)
{
	p_dormant_active = p_dormant_used = false;
	zone_built = zone_ok = zone_on = false;
	zone_npts = 0;
	zone_player = -1;
	zone_announce = 0;
	zone_hard_now = zone_hard_last = 0;
	P_DormantResetStats();
}
void P_DormantTouch(mobj_t *mo)
{
	if (!mo) return;
	mo->thinker.zonesleep = 0;
	if ((!p_dormant_active && !p_dormant_used) || levelloading) return;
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
// Short-lived effects (dust, sparks, fire trails) count down through their
// states and then remove themselves. Put to sleep far from the player they
// never got there: Red Volcano's pumas kept leaving new trails on top of the
// frozen ones, thousands of them, all of them drawn.
static boolean DormantExpiring(mobj_t *mo)
{
	const state_t *st = mo->state;
	INT32 i;
	if (!st || mo->tics == -1)
		return false;
	for (i = 0; i < 24; i++) // longer than this: a loop, or no hurry
	{
		if (st->nextstate == S_NULL)
			return true;
		if ((unsigned)st->nextstate >= NUMSTATES)
			return false;
		st = &states[st->nextstate];
		if (st == mo->state || st->tics == -1)
			return false;
	}
	return false;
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
	return !DormantExpiring(mo);
}

// ---------------------------------------------------------------------------
// Level sections ("zones"), on by default (vitazones).
//
// Each level is split into sections (three or more) along its route: the player start
// and the star posts, in star post order. Every object belongs to the section
// of the route point nearest to it. Only the player's section runs; objects in
// the others go into hard sleep (no thinking at all), with these overrides,
// highest priority first:
//   1. Safety: players, bosses, missiles, dying things, things on a timer,
//      enemies chasing a player, non-enemies that are moving, anything a
//      touch or a hit just woke, Lua-hooked and custom objects, and anything
//      attached to a player, a boss or something in the live region.
//   2. The sphere: anything within vitazoneradius (true 3D distance) of the
//      player, the camera or an away-view camera. It wakes at the radius and
//      only sleeps again 512 units further out, and stays awake at least 3 s.
//   3. The section rule above.
// Levels with fewer than three route points, NiGHTS and special stages are
// left alone. Single player only, like everything else here.
// ---------------------------------------------------------------------------
#define ZONE_HARD 1u
#define ZONE_MAXPOINTS 64
#define ZONE_HYST 512
#define ZONE_SETTLE 10
#define ZONE_MINAWAKE (3*TICRATE)

static consvar_t cv_zones = CVAR_INIT("vitazones", "On", 0, CV_OnOff, NULL);
static CV_PossibleValue_t zone_radius_cons[] = {{1024, "MIN"}, {16384, "MAX"}, {0, NULL}};
static consvar_t cv_zoneradius = CVAR_INIT("vitazoneradius", "3072", 0, zone_radius_cons, NULL);
// Testing aid: notes about sections and sleepers in the log file. Never on
// screen, off by default and not saved.
static consvar_t cv_zonelog = CVAR_INIT("vitazonelog", "Off", 0, CV_OnOff, NULL);
// Sections per level: 0 = Auto (one per ~800 objects, 3 to 6), or a fixed
// 3 to 8. Never more than the level has route points.
static CV_PossibleValue_t zone_sections_cons[] = {{0, "MIN"}, {8, "MAX"}, {0, NULL}};
static consvar_t cv_zonesections = CVAR_INIT("vitazonesections", "0", 0, zone_sections_cons, NULL);
#define ZONE_OBJS_PER_SECTION 800
// How hard large levels (2000+ objects) are cut:
//   Normal: a few big sections, everything in the player's section runs
//   Strong: every star post is its own section, the sphere is 2048, and even
//           objects in the player's own section sleep past 3072
//   Max:    same with 1536 and 2048
// Smaller levels always use Normal.
static CV_PossibleValue_t zone_level_cons[] = {{0, "Normal"}, {1, "Strong"}, {2, "Max"}, {0, NULL}};
static consvar_t cv_zonelevel = CVAR_INIT("vitazonelevel", "Strong", 0, zone_level_cons, NULL);
#define ZONE_BIGLEVEL 2000
static boolean zone_big;
static INT32 ZoneRadius(void)
{
	if (!zone_big || !cv_zonelevel.value)
		return cv_zoneradius.value;
	return min(cv_zoneradius.value, cv_zonelevel.value == 2 ? 1536 : 2048);
}
static INT32 ZoneReach(void) // inside the player's section; 0 = all of it
{
	if (!zone_big || !cv_zonelevel.value)
		return 0;
	return cv_zonelevel.value == 2 ? 2048 : 3072;
}

static struct { fixed_t x, y, z; UINT8 section; } zone_pts[ZONE_MAXPOINTS];
static boolean zone_built, zone_ok, zone_on;
static tic_t zone_announce;
static UINT32 zone_hard_now, zone_hard_last;
static UINT64 zone_hard_total, zone_tics;

static INT64 ZoneDist2(fixed_t ax, fixed_t ay, fixed_t az, fixed_t bx, fixed_t by, fixed_t bz)
{
	INT64 dx = ((INT64)ax - bx) >> FRACBITS;
	INT64 dy = ((INT64)ay - by) >> FRACBITS;
	INT64 dz = ((INT64)az - bz) >> FRACBITS;
	return dx*dx + dy*dy + dz*dz;
}

static INT32 ZoneNearestPoint(fixed_t x, fixed_t y, fixed_t z, INT32 section, INT64 *dist2)
{
	INT32 i, best = -1;
	INT64 bd = 0;
	for (i = 0; i < zone_npts; ++i)
	{
		INT64 d;
		if (section >= 0 && zone_pts[i].section != section)
			continue;
		d = ZoneDist2(x, y, z, zone_pts[i].x, zone_pts[i].y, zone_pts[i].z);
		if (best < 0 || d < bd)
		{
			best = i;
			bd = d;
		}
	}
	if (dist2) *dist2 = bd;
	return best;
}

static INT32 ZoneSectionOf(mobj_t *mo)
{
	if ((mo->zone_flags & ZONE_HARD) && mo->zone_sect)
		return mo->zone_sect - 1; // sleepers don't move
	{
	INT32 p = ZoneNearestPoint(mo->x, mo->y, mo->z + mo->height/2, -1, NULL);
	return p < 0 ? -1 : zone_pts[p].section;
	}
}

static int ZoneOrderCmp(const void *a, const void *b)
{
	return (*(const INT32 *)a > *(const INT32 *)b) - (*(const INT32 *)a < *(const INT32 *)b);
}

static void ZoneBuild(void)
{
	thinker_t *th;
	INT32 orders[ZONE_MAXPOINTS], uniq[ZONE_MAXPOINTS];
	INT32 i, j, nuniq = 0, nobjs = 0, want;

	zone_built = true;
	zone_ok = false;
	zone_npts = 0;
	zone_player = -1;

	if ((maptol & TOL_NIGHTS) || G_IsSpecialStage(gamemap))
	{
		if (cv_zonelog.value)
			I_OutputMsg("Zones: off for this level (NiGHTS / special stage)\n");
		return;
	}

	if (playerstarts[0])
	{
		fixed_t x = playerstarts[0]->x << FRACBITS, y = playerstarts[0]->y << FRACBITS;
		zone_pts[0].x = x;
		zone_pts[0].y = y;
		zone_pts[0].z = R_PointInSubsector(x, y)->sector->floorheight + (playerstarts[0]->z << FRACBITS);
		orders[0] = 0;
		zone_npts = 1;
	}

	for (th = thlist[THINK_MOBJ].next; th != &thlist[THINK_MOBJ]; th = th->next)
	{
		mobj_t *mo;
		if (th->function == (actionf_p1)P_SceneryThinker)
			nobjs++;
		if (th->function != (actionf_p1)P_MobjThinker)
			continue;
		mo = (mobj_t *)th;
		nobjs++;
		if (mo->type != MT_STARPOST || P_MobjWasRemoved(mo) || zone_npts >= ZONE_MAXPOINTS)
			continue;
		zone_pts[zone_npts].x = mo->x;
		zone_pts[zone_npts].y = mo->y;
		zone_pts[zone_npts].z = mo->z;
		orders[zone_npts] = mo->health; // star post number + 1; the start is 0
		zone_npts++;
	}

	for (i = 0; i < zone_npts; ++i)
		uniq[i] = orders[i];
	qsort(uniq, zone_npts, sizeof (INT32), ZoneOrderCmp);
	for (i = 0; i < zone_npts; ++i)
		if (!nuniq || uniq[nuniq-1] != uniq[i])
			uniq[nuniq++] = uniq[i];

	zone_big = nobjs >= ZONE_BIGLEVEL;
	if (nuniq < 3)
	{
		if (cv_zonelog.value)
			I_OutputMsg("Zones: off for this level (only %d route points)\n", nuniq);
		zone_npts = 0;
		return;
	}

	if (cv_zonesections.value >= 3)
		want = cv_zonesections.value;
	else
	{
		want = nobjs / ZONE_OBJS_PER_SECTION;
		if (want < 3) want = 3;
		if (want > 6) want = 6;
		if (zone_big && cv_zonelevel.value)
			want = nuniq;
	}
	zone_sections = min(want, nuniq);

	for (i = 0; i < zone_npts; ++i)
	{
		for (j = 0; j < nuniq && uniq[j] != orders[i]; ++j)
			;
		zone_pts[i].section = (UINT8)((j * zone_sections) / nuniq);
	}
	zone_ok = true;
	if (cv_zonelog.value)
		I_OutputMsg("Zones: on, %d objects, %d route points split into %d sections\n", nobjs, nuniq, zone_sections);
}

// Called once per tic before thinkers run.
static void AwakeLog(void);
static void ZoneUpdate(void)
{
	mobj_t *pmo;
	INT64 dbest, dcur;
	INT32 best;

	zone_hard_last = zone_hard_now;
	zone_hard_now = 0;
	zone_on = false;

	if (!cv_zones.value || !p_dormant_active || DormantBlocked() || splitscreen)
		return;
	if (!zone_built)
		ZoneBuild();
	if (!zone_ok)
		return;

	pmo = players[consoleplayer].mo;
	if (!playeringame[consoleplayer] || !pmo || P_MobjWasRemoved(pmo))
		return;

	best = ZoneNearestPoint(pmo->x, pmo->y, pmo->z, -1, &dbest);
	if (best < 0)
		return;
	if (zone_player < 0)
		zone_player = zone_pts[best].section;
	else if (zone_pts[best].section != zone_player)
	{
		// Don't flip back and forth on a boundary: the new section's point has
		// to be clearly nearer than the current section's nearest point.
		ZoneNearestPoint(pmo->x, pmo->y, pmo->z, zone_player, &dcur);
		if (sqrt((double)dcur) > sqrt((double)dbest) + ZONE_HYST)
		{
			zone_player = zone_pts[best].section;
			zone_announce = leveltime + 2*TICRATE;
		}
	}

	zone_on = true;
	AwakeLog();
	zone_tics++;
	zone_hard_total += zone_hard_last;

	if (cv_zonelog.value && zone_announce && leveltime == zone_announce)
	{
		I_OutputMsg("Zones: section %d of %d, %u objects in hard sleep\n",
			zone_player + 1, zone_sections, zone_hard_last);
		zone_announce = 0;
	}
	if (leveltime == 3*TICRATE && cv_zonelog.value)
		I_OutputMsg("Zones: section %d of %d, %u objects in hard sleep\n",
			zone_player + 1, zone_sections, zone_hard_last);
}

static boolean ZoneNearViewer(mobj_t *mo, INT64 r)
{
	INT32 i;
	fixed_t cz = mo->z + mo->height/2;
	INT64 r2 = r*r;
	for (i = 0; i < MAXPLAYERS; ++i)
	{
		mobj_t *v;
		if (!playeringame[i])
			continue;
		v = players[i].mo;
		if (v && !P_MobjWasRemoved(v) && ZoneDist2(mo->x, mo->y, cz, v->x, v->y, v->z) <= r2)
			return true;
		v = players[i].awayviewmobj;
		if (players[i].awayviewtics && v && !P_MobjWasRemoved(v)
			&& ZoneDist2(mo->x, mo->y, cz, v->x, v->y, v->z) <= r2)
			return true;
	}
	if (camera.chase && ZoneDist2(mo->x, mo->y, cz, camera.x, camera.y, camera.z) <= r2)
		return true;
	return false;
}

// Would this object be live by position alone (in the sphere or the
// player's section)? Used for attachments, without recursing.
static boolean ZoneLiveByPosition(mobj_t *mo)
{
	if (ZoneNearViewer(mo, ZoneRadius() + ZONE_HYST))
		return true;
	return ZoneSectionOf(mo) == zone_player && (!ZoneReach() || ZoneNearViewer(mo, ZoneReach() + ZONE_HYST));
}

// Enemies that spotted the player used to stay awake for good, from anywhere
// in the level. On: once they are as far off as anything else that sleeps,
// they pause in mid-chase, and carry on when the player comes back.
consvar_t cv_chasesleep = CVAR_INIT("vitachasesleep", "Off", CV_SAVE, CV_OnOff, NULL);

// Census: what stays awake, and why. Counted while the objects are re-decided
// anyway, so it needs no pass of its own. One log line every 10 seconds.
enum { AW_KIND, AW_RECENT, AW_CHASE, AW_MOVING, AW_REFPLAYER, AW_REFLIVE, AW_NEAR, AW_REASONS };
static const char *const aw_names[AW_REASONS] = {"kind", "just_woken", "chasing", "moving", "tied_to_player", "tied_to_live", "near"};
static INT32 aw_reason;
static UINT32 aw_count[AW_REASONS], aw_far[AW_REASONS], aw_touched;
static UINT16 aw_types[MT_FIRSTFREESLOT][AW_REASONS];
static tic_t aw_start;

static void AwakeReset(void)
{
	memset(aw_count, 0, sizeof aw_count);
	memset(aw_far, 0, sizeof aw_far);
	memset(aw_types, 0, sizeof aw_types);
	aw_touched = 0;
	aw_start = leveltime;
}

static void AwakeCount(mobj_t *mo)
{
	aw_count[aw_reason]++;
	if (aw_reason == AW_NEAR || ZoneLiveByPosition(mo))
		return;
	aw_far[aw_reason]++;
	if (mo->type < MT_FIRSTFREESLOT && aw_types[mo->type][aw_reason] < UINT16_MAX)
		aw_types[mo->type][aw_reason]++;
}

static void AwakeLog(void)
{
	char line[1600]; // longest possible line is under 1000
	size_t len;
	INT32 i, j, n;
	const UINT32 rounds = (leveltime - aw_start) / 8; // every object is decided once per 8 tics

	if (leveltime < aw_start)
		AwakeReset();
	if (leveltime - aw_start < 10*TICRATE)
		return;
	if (cv_zonelog.value && rounds)
	{
		len = snprintf(line, sizeof line, "Awake: section %d, asleep %u, touched_per_tic %u | all", zone_player + 1, zone_hard_last,
			aw_touched / (UINT32)(leveltime - aw_start));
		for (i = 0; i < AW_REASONS; i++)
			len += snprintf(line + len, sizeof line - len, " %s=%u", aw_names[i], aw_count[i] / rounds);
		len += snprintf(line + len, sizeof line - len, " | far");
		for (i = 0; i < AW_NEAR; i++)
			len += snprintf(line + len, sizeof line - len, " %s=%u", aw_names[i], aw_far[i] / rounds);
		len += snprintf(line + len, sizeof line - len, " | far types");
		for (n = 0; n < 12; n++)
		{
			INT32 bt = 0, br = 0;
			for (i = 0; i < MT_FIRSTFREESLOT; i++)
				for (j = 0; j < AW_REASONS; j++)
					if (aw_types[i][j] > aw_types[bt][br])
						bt = i, br = j;
			if (aw_types[bt][br] < rounds)
				break;
			len += snprintf(line + len, sizeof line - len, " %d:%s=%u", bt, aw_names[br], aw_types[bt][br] / rounds);
			aw_types[bt][br] = 0;
		}
		I_OutputMsg("%s\n", line);
	}
	AwakeReset();
}

static boolean ZoneShouldSleep(mobj_t *mo, boolean hard)
{
	mobj_t *refs[4];
	INT32 i;
	boolean chasing = false;

	aw_reason = AW_KIND;

	// 1. Safety rules
	if (leveltime < ZONE_SETTLE)
		return false; // let everything drop to its floor or ceiling first
	if (mo->player || mo->type >= MT_FIRSTFREESLOT || mo->thinker.removing
		|| mo->health <= 0 || mo->fuse
		|| (mo->flags & (MF_BOSS|MF_MISSILE)) || LUA_DormantHook(mo->type)
		|| DormantExpiring(mo))
		return false;
	aw_reason = AW_RECENT;
	if (mo->zone_wake && leveltime - mo->zone_wake < ZONE_MINAWAKE)
		return false;
	if (mo->flags & MF_ENEMY)
	{
		aw_reason = AW_CHASE;
		chasing = mo->target && !P_MobjWasRemoved(mo->target) && mo->target->player;
		if (chasing && !cv_chasesleep.value)
			return false; // chasing someone
	}
	else if ((aw_reason = AW_MOVING), (mo->momx || mo->momy || mo->momz))
		return false; // thrown, pushed, carried, falling
	refs[0] = mo->target; refs[1] = mo->tracer; refs[2] = mo->hnext; refs[3] = mo->hprev;
	for (i = 0; i < 4; ++i)
	{
		mobj_t *r = refs[i];
		if (!r || P_MobjWasRemoved(r))
			continue;
		if (i == 0 && chasing)
			continue; // the one it chases, which the distance rules below cover
		aw_reason = (r->player || (r->flags & MF_BOSS)) ? AW_REFPLAYER : AW_REFLIVE;
		if (aw_reason == AW_REFPLAYER || ZoneLiveByPosition(r))
			return false;
	}

	aw_reason = AW_NEAR;
	// 2. The sphere (wake at the radius, sleep only past radius + 512)
	if (ZoneNearViewer(mo, ZoneRadius() + (hard ? 0 : ZONE_HYST)))
		return false;

	// 3. Sections
	if (ZoneSectionOf(mo) != zone_player)
		return true;
	return ZoneReach() && !ZoneNearViewer(mo, ZoneReach() + (hard ? 0 : ZONE_HYST));
}

// TRUE: skip this object's thinker this tic.
static boolean ZoneHardSleep(mobj_t *mo)
{
	boolean hard = (mo->zone_flags & ZONE_HARD) != 0;

	if (mo->dormant_flags & DORMANT_WAKE)
	{
		// Touched, hit, or pushed by a moving floor while asleep.
		aw_touched++;
		if (hard)
		{
			mo->zone_flags &= ~ZONE_HARD;
			mo->zone_wake = leveltime;
		}
		return false;
	}

	// Re-decide every 8 tics per object (staggered); keep the decision between.
	if (((leveltime + ((size_t)mo >> 6)) & 7) == 0)
	{
		boolean sleep = ZoneShouldSleep(mo, hard);
		if (!sleep && cv_zonelog.value)
			AwakeCount(mo);
		if (sleep && !hard)
		{
			mo->zone_sect = (UINT8)(ZoneSectionOf(mo) + 1);
			mo->zone_flags |= ZONE_HARD;
		}
		else if (!sleep && hard)
		{
			mo->zone_flags &= ~ZONE_HARD;
			mo->zone_wake = leveltime;
		}
		hard = sleep;
	}
	if (hard)
		zone_hard_now++;
	return hard;
}

// Skip sleepers straight from the object list. Off = old behaviour, where
// every sleeping object is loaded and asked again each tic.
static consvar_t cv_fastskip = CVAR_INIT("vitafastskip", "On", 0, CV_OnOff, NULL);
boolean P_ZoneFastSkip(void)
{
	return zone_on && cv_fastskip.value;
}
void P_ZoneAddSkipped(UINT32 n)
{
	zone_hard_now += n;
}

boolean P_DormantSkip(mobj_t *mo)
{
	if (zone_on && ZoneHardSleep(mo))
	{
		mo->dormant_flags |= DORMANT_ASLEEP;
		p_dormant_used = true;
		if (!mo->thinker.zonesleep)
			mo->thinker.zonesleep = 1;
		return true;
	}
	mo->thinker.zonesleep = 0;
	if (mo->zone_flags & ZONE_HARD)
	{
		// Zones were switched off or the level changed state: wake normally.
		mo->zone_flags &= ~ZONE_HARD;
		mo->zone_wake = leveltime;
	}
	if (p_dormant_active) dormant_checks++;
	if (DormantEligible(mo))
	{
		mo->dormant_flags |= DORMANT_ASLEEP;
		p_dormant_used = true;
		dormant_skips++;
		return true;
	}
	P_DormantTouch(mo);
	// Only when a moving sector was put off meanwhile (P_DormantClip). The
	// height clip is not harmless otherwise: springs set into a platform, or
	// packed together, get lifted on top of it.
	if (((mo->dormant_flags & DORMANT_DIRTY)
		|| ((mo->dormant_flags & DORMANT_RODE) && !NoPlayerNear(mo, SPIKE_FAR)))
		&& !(mo->dormant_flags & DORMANT_REFRESH))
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
boolean P_ZoneTouchWakes(mobj_t *t)
{
	if (!t || P_MobjWasRemoved(t))
		return false;
	// A torch's drifting flame touches the torch that made it. That woke the
	// torch, which made another one: once lit, torches never slept again.
	// These particles collide with nothing, so they have no one to wake.
	if (t->type == MT_FLAMEPARTICLE)
		return false;
	if (t->player || (t->flags & (MF_MISSILE|MF_BOSS)) || t->momx || t->momy || t->momz)
		return true;
	if ((t->flags & MF_ENEMY) && t->target && !P_MobjWasRemoved(t->target) && t->target->player)
		return true;
	return false;
}

boolean P_DormantClip(mobj_t *mo)
{
	if (mo->zone_flags & ZONE_HARD)
	{
		// Put off before, and nothing woke it since: no need to ask it all again
		if (cv_spikefar.value && p_dormant_active
			&& (mo->dormant_flags & (DORMANT_ASLEEP|DORMANT_DIRTY|DORMANT_WAKE)) == (DORMANT_ASLEEP|DORMANT_DIRTY))
		{
			dormant_clips++;
			return true;
		}
	}
	else if (P_SpikeRideFar(mo))
		return true;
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
	fprintf(out, "Zones|map=MAP%02d|switch=%s|built=%u|active=%u|routepoints=%d|sections=%d|section=%d|hardsleep_per_tic=%.0f|radius=%d\n",
		gamemap, cv_zones.value ? "on" : "off", (unsigned)zone_built,
		(unsigned)(cv_zones.value && zone_ok), zone_npts, zone_ok ? zone_sections : 0, zone_player + 1,
		zone_tics ? (double)zone_hard_total / (double)zone_tics : 0.0, ZoneRadius());
	fflush(out);
}
