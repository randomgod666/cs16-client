// Offline practice aim assist for cs16-client. Players only. Everything here,
// ESP and triggerbot included, works online and in all modes.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "hud.h"
#include "cl_util.h"
#include "const.h"
#include "cl_entity.h"
#include "entity_state.h"
#include "pmtrace.h"
#include "pm_defs.h"
#include "event_api.h"
#include "net_api.h"
#include "usercmd.h"
#include "triangleapi.h"
#include "studio.h"

#include "aim_math.h"
#include "aim_assist.h"

bool CL_IsDead(); // health.cpp

namespace
{
const float kStandHalf = 36.0f, kDuckHalf = 18.0f;
const float kHeadRadius = 5.0f;

const int kMaxPoints = 32;
const int kMaxScanEntities = 1024;
const float kStandMinZ = -kStandHalf, kStandMaxZ = kStandHalf;
const float kDuckMinZ = -kDuckHalf, kDuckMaxZ = kDuckHalf;

const int kUnsetId = -1;
const int kHitGroupHead = 1;
const int kHitGroupChest = 2;
const int kHitGroupStomach = 3;

const char *const kNonGunNames[] = { "weapon_knife", "weapon_c4", "weapon_hegrenade", "weapon_smokegrenade", "weapon_flashbang" };
const int kNonGunCount = (int)( sizeof( kNonGunNames ) / sizeof( kNonGunNames[0] ) );

const char *const kSniperNames[] = { "weapon_scout", "weapon_awp", "weapon_sg550", "weapon_g3sg1" };
const int kSniperCount = (int)( sizeof( kSniperNames ) / sizeof( kSniperNames[0] ) );

const float kHitboxMaxAge = 0.15f;
const float kTriggerReach = 8192.0f;
const int kMaxHitboxes = 128;

cvar_t *c_mode;
cvar_t *c_fov;
cvar_t *c_range;
cvar_t *c_time;
cvar_t *c_maxspeed;
cvar_t *c_height;
cvar_t *c_chest;
cvar_t *c_zone;
cvar_t *c_rcs;
cvar_t *c_userspeed;
cvar_t *c_near;
cvar_t *c_far;
cvar_t *c_pre;
cvar_t *c_pre_range;
cvar_t *c_pre_fov;
cvar_t *c_pre_time;
cvar_t *c_pre_speed;
cvar_t *c_pre_zone;
cvar_t *c_teamcheck;
cvar_t *c_visible;
cvar_t *c_friction;
cvar_t *c_friction_min;
cvar_t *c_head_drop;
cvar_t *c_predict;
cvar_t *c_usebones;
cvar_t *c_multipoint;
cvar_t *c_weaponfilter;
cvar_t *c_sniper;
cvar_t *c_lock;
cvar_t *c_lock_margin;
cvar_t *c_triggerbot;
cvar_t *c_trig_delay;
cvar_t *c_trig_jitter;
cvar_t *c_esp, *c_esp_name, *c_esp_dist, *c_esp_team, *c_esp_range;
cvar_t *c_debug;

int g_triggerPhase = 0;
int g_trigTarget = 0;
float g_trigStartTime = 0.0f;
float g_trigDelay = 0.12f;
char g_weaponName[48] = "";

float TrigJitter()
{
	static unsigned int st = 0x9E3779B9u;
	st ^= st << 13;
	st ^= st >> 17;
	st ^= st << 5;
	return (float)( st & 0xFFFF ) / 32767.5f - 1.0f;
}

struct EspCacheEntry
{
	float origin[3];
	float velocity[3];
	float zMin;
	float zMax;
	int usehull;
	int team;
	int modelindex;
	bool valid;
	bool wasAlive;
	float lastUpdate;
};
EspCacheEntry g_espCache[MAX_PLAYERS + 1];
const float kEspCacheMaxAge = 3.0f;

void WarnOnce( bool &flag, const char *msg )
{
	if( flag )
		return;
	flag = true;
	gEngfuncs.pfnConsolePrint( msg );
}

struct State
{
	float punch[3];
	float applied[2];
	bool  rcsLatched;
	float velocity[2];
	float lastOut[2];
	bool  haveLast;
	float release;
	int   target;
	float lookScale;
	bool  wasPreAim;
	bool  triggerOn;
};
State s = { {0,0,0}, {0,0}, false, {0,0}, {0,0}, false, 0.0f, 0, 1.0f, false, false };

float Cv( const cvar_t *c, float fallback )
{
	return ( c && std::isfinite( c->value ) ) ? c->value : fallback;
}

class PlayerTraceScope
{
public:
	explicit PlayerTraceScope( const cl_entity_t *me )
	{
		gEngfuncs.pEventAPI->EV_SetUpPlayerPrediction( false, true );
		gEngfuncs.pEventAPI->EV_PushPMStates();
		gEngfuncs.pEventAPI->EV_SetSolidPlayers( me ? me->index - 1 : -1 );
	}
	~PlayerTraceScope()
	{
		gEngfuncs.pEventAPI->EV_PopPMStates();
	}
	PlayerTraceScope( const PlayerTraceScope & ) = delete;
	PlayerTraceScope &operator=( const PlayerTraceScope & ) = delete;
};

bool MyTeamKnown( const cl_entity_t *me )
{
	const int t = g_PlayerExtraInfo[me->index].teamnumber;
	return t == TEAM_TERRORIST || t == TEAM_CT;
}

bool NameInList( const char *name, const char *const *list, int count )
{
	for( int i = 0; i < count; i++ )
	{
		if( std::strcmp( name, list[i] ) == 0 )
			return true;
	}
	return false;
}

bool WeaponIsSniper()
{
	return g_weaponName[0] != '\0' && NameInList( g_weaponName, kSniperNames, kSniperCount );
}

bool WeaponAllowsAssist()
{
	if( Cv( c_weaponfilter, 1.0f ) == 0.0f || g_weaponName[0] == '\0' )
		return true;
	return !NameInList( g_weaponName, kNonGunNames, kNonGunCount );
}

bool HitGroupsConfigured()
{
	return kHitGroupHead != kUnsetId && kHitGroupChest != kUnsetId && kHitGroupStomach != kUnsetId;
}

struct HitboxSnapshot
{
	float time;
	bool valid[3];
	float pos[3][3];
};
HitboxSnapshot g_hitboxes[MAX_PLAYERS + 1];

bool GetHitboxPoint( int entIndex, int slot, float now, float out[3] )
{
	if( entIndex < 1 || entIndex > MAX_PLAYERS || slot < 0 || slot > 2 )
		return false;
	const HitboxSnapshot &s = g_hitboxes[entIndex];
	if( !s.valid[slot] )
		return false;
	const float age = now - s.time;
	if( !std::isfinite( age ) || age < 0.0f || age > kHitboxMaxAge )
		return false;
	if( !AimMath::IsFinite3( s.pos[slot] ) )
		return false;
	out[0] = s.pos[slot][0];
	out[1] = s.pos[slot][1];
	out[2] = s.pos[slot][2];
	return true;
}

bool g_everCaptured = false;
bool g_warnedHitgroup = false;

int BuildAimPoints( const cl_entity_t *ent, const float eye[3], float prefHeight, float zMin, float zMax, bool multi, const float *bonePoint, float pts[][3], int maxPts )
{
	static const float kHeights[] = { 0.88f, 0.78f, 0.68f, 0.55f, 0.42f, 0.28f, 0.12f };
	const int nh = (int)( sizeof( kHeights ) / sizeof( kHeights[0] ) );

	int count = 0;
	if( bonePoint && maxPts > 0 )
	{
		pts[count][0] = bonePoint[0];
		pts[count][1] = bonePoint[1];
		pts[count][2] = bonePoint[2];
		count++;
		if( !multi )
			return count;
	}

	float order[1 + 7];
	int n = 0;
	order[n++] = prefHeight;
	if( multi )
	{
		bool used[7] = { false, false, false, false, false, false, false };
		for( int k = 0; k < nh; k++ )
		{
			int bestJ = -1;
			float bestD = 1000.0f;
			for( int j = 0; j < nh; j++ )
			{
				if( used[j] )
					continue;
				const float d = kHeights[j] > prefHeight ? kHeights[j] - prefHeight : prefHeight - kHeights[j];
				if( d < bestD )
				{
					bestD = d;
					bestJ = j;
				}
			}
			if( bestJ < 0 )
				break;
			used[bestJ] = true;
			if( bestD >= 0.04f )
				order[n++] = kHeights[bestJ];
		}
	}

	for( int k = 0; k < n && count < maxPts; k++ )
	{
		pts[count][0] = ent->origin[0];
		pts[count][1] = ent->origin[1];
		pts[count][2] = ent->origin[2] + zMin + ( zMax - zMin ) * order[k];
		count++;
	}
	if( multi )
	{
		float dx = ent->origin[0] - eye[0], dy = ent->origin[1] - eye[1];
		const float len = std::sqrt( dx * dx + dy * dy );
		if( len > 1.0f )
		{
			const float sx = dy / len * 7.0f, sy = -dx / len * 7.0f;
			for( int side = -1; side <= 1; side += 2 )
			{
				for( int k = 0; k < n && count < maxPts; k++ )
				{
					pts[count][0] = ent->origin[0] + sx * side;
					pts[count][1] = ent->origin[1] + sy * side;
					pts[count][2] = ent->origin[2] + zMin + ( zMax - zMin ) * order[k];
					count++;
				}
			}
		}
	}
	return count;
}

void Reset()
{
	s.triggerOn = false;
	g_triggerPhase = 0;
	g_trigTarget = 0;
	g_trigStartTime = 0.0f;
	s.applied[0] = s.applied[1] = 0.0f;
	s.velocity[0] = s.velocity[1] = 0.0f;
	s.rcsLatched = false;
	s.haveLast = false;
	s.release = 0.0f;
	s.target = 0;
	s.lookScale = 1.0f;
}

struct Target
{
	int   index;
	float error[2];
	float errorDeg;
	float distance;
};

bool GetEyePosition( cl_entity_t *me, float out[3] )
{
	float viewOfs[3] = { 0.0f, 0.0f, 0.0f };
	gEngfuncs.pEventAPI->EV_LocalPlayerViewheight( viewOfs );
	for( int i = 0; i < 3; i++ )
		out[i] = me->origin[i] + viewOfs[i];
	return AimMath::IsFinite3( out );
}

void UpdateEspCache( cl_entity_t *me )
{
	if( !me )
		return;
	const float now = gEngfuncs.GetClientTime();
	const int maxClients = gEngfuncs.GetMaxClients();
	for( int i = 1; i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		if( !ent || !ent->player || ent == me || ent->index == me->index )
			continue;
		if( ent->curstate.messagenum >= me->curstate.messagenum
			&& ent->curstate.modelindex != 0
			&& !( ent->curstate.effects & EF_NODRAW )
			&& !ent->curstate.spectator
			&& ent->curstate.solid != SOLID_NOT
			&& !g_PlayerExtraInfo[ent->index].dead )
		{
			EspCacheEntry &c = g_espCache[i];
			if( c.valid && ( now - c.lastUpdate ) > 0.0f && ( now - c.lastUpdate ) < 0.5f )
			{
				const float dt = now - c.lastUpdate;
				c.velocity[0] = ( ent->origin[0] - c.origin[0] ) / dt;
				c.velocity[1] = ( ent->origin[1] - c.origin[1] ) / dt;
				c.velocity[2] = ( ent->origin[2] - c.origin[2] ) / dt;
			}
			else
			{
				c.velocity[0] = ent->curstate.velocity[0];
				c.velocity[1] = ent->curstate.velocity[1];
				c.velocity[2] = ent->curstate.velocity[2];
			}
			c.origin[0] = ent->origin[0];
			c.origin[1] = ent->origin[1];
			c.origin[2] = ent->origin[2];
			float zMin = ent->curstate.mins[2], zMax = ent->curstate.maxs[2];
			if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
			{
				const bool ducking = ent->curstate.usehull == 1;
				zMin = ducking ? kDuckMinZ : kStandMinZ;
				zMax = ducking ? kDuckMaxZ : kStandMaxZ;
			}
			c.zMin = zMin;
			c.zMax = zMax;
			c.usehull = ent->curstate.usehull;
			c.team = g_PlayerExtraInfo[ent->index].teamnumber;
			c.modelindex = ent->curstate.modelindex;
			c.valid = true;
			c.wasAlive = true;
			c.lastUpdate = now;
		}
	}
}

bool IsValidTarget( cl_entity_t *me, cl_entity_t *ent, int maxClients, bool teamCheck )
{
	if( !ent || ent == me || ent->index == me->index || !ent->player )
		return false;
	if( ent->index < 1 || ent->index > maxClients || ent->index > MAX_PLAYERS )
		return false;
	if( ent->curstate.messagenum < me->curstate.messagenum )
		return false;
	if( ent->curstate.modelindex == 0 || ( ent->curstate.effects & EF_NODRAW ) )
		return false;
	if( ent->curstate.spectator || ent->curstate.solid == SOLID_NOT )
		return false;
	const extra_player_info_t &info = g_PlayerExtraInfo[ent->index];
	if( info.dead )
		return false;
	if( teamCheck && MyTeamKnown( me ) )
	{
		if( info.teamnumber != TEAM_TERRORIST && info.teamnumber != TEAM_CT )
			return false;
		if( info.teamnumber == g_PlayerExtraInfo[me->index].teamnumber )
			return false;
	}
	return true;
}

bool IsVisible( const float eye[3], const float point[3], int targetIndex )
{
	pmtrace_t tr;
	float start[3] = { eye[0], eye[1], eye[2] };
	float end[3] = { point[0], point[1], point[2] };
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 );
	gEngfuncs.pEventAPI->EV_PlayerTrace( start, end, PM_STUDIO_BOX, -1, &tr );
	return tr.fraction >= 1.0f || gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr ) == targetIndex;
}

struct PredictTrack
{
	float origin[3];
	float vel[2];
	float time;
	bool valid;
};
PredictTrack g_predict[MAX_PLAYERS + 1];
const float kPredictMaxSpeed = 320.0f;

void PredictUpdate( const cl_entity_t *ent, float now )
{
	if( ent->index < 1 || ent->index > MAX_PLAYERS )
		return;
	PredictTrack &t = g_predict[ent->index];
	const float dt = now - t.time;
	if( t.valid && dt > 0.001f && dt < 0.25f )
	{
		const float vx = ( ent->origin[0] - t.origin[0] ) / dt;
		const float vy = ( ent->origin[1] - t.origin[1] ) / dt;
		t.vel[0] += ( vx - t.vel[0] ) * 0.5f;
		t.vel[1] += ( vy - t.vel[1] ) * 0.5f;
	}
	else if( !t.valid || dt >= 0.25f || dt < 0.0f )
	{
		t.vel[0] = t.vel[1] = 0.0f;
	}
	else
	{
		return;
	}
	t.origin[0] = ent->origin[0];
	t.origin[1] = ent->origin[1];
	t.origin[2] = ent->origin[2];
	t.time = now;
	t.valid = true;
}

bool EvaluateEntity( cl_entity_t *me, cl_entity_t *ent, const float eye[3], const float gunAngles[3],
	float punchDeg, bool preAim, Target &out )
{
	if( !IsValidTarget( me, ent, gEngfuncs.GetMaxClients(), Cv( c_teamcheck, 1.0f ) != 0.0f ) )
		return false;

	PredictUpdate( ent, gEngfuncs.GetClientTime() );

	float zMin = ent->curstate.mins[2], zMax = ent->curstate.maxs[2];
	if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
	{
		zMax = ent->curstate.usehull == 1 ? kDuckHalf : kStandHalf;
		zMin = -zMax;
	}

	float point[3] = { ent->origin[0], ent->origin[1], ent->origin[2] };
	if( !AimMath::IsFinite3( point ) )
		return false;
	const float dx = point[0] - eye[0], dy = point[1] - eye[1], dz = point[2] - eye[2];
	out.distance = std::sqrt( dx * dx + dy * dy + dz * dz );
	const float range = preAim ? Cv( c_pre_range, 800.0f ) : Cv( c_range, 0.0f );
	if( range > 0.0f && out.distance > range )
		return false;

	const float chestBlend = AimMath::ChestBlend( punchDeg, out.distance,
		Cv( c_near, 500.0f ), Cv( c_far, 1500.0f ) );
	const float head = AimMath::Clamp( Cv( c_height, 0.85f ), 0.0f, 1.0f );
	const float chest = AimMath::Clamp( Cv( c_chest, 0.70f ), 0.0f, 1.0f );
	const float height = head + ( chest - head ) * chestBlend;
	float bone[3], chestBone[3];
	const float now = gEngfuncs.GetClientTime();
	const bool haveBone = Cv( c_usebones, 1.0f ) != 0.0f && GetHitboxPoint( ent->index, 0, now, bone );
	if( haveBone && GetHitboxPoint( ent->index, 1, now, chestBone ) )
	{
		for( int i = 0; i < 3; i++ )
			bone[i] += ( chestBone[i] - bone[i] ) * chestBlend;
	}

	float pts[kMaxPoints][3];
	const bool needVisible = Cv( c_visible, 1.0f ) != 0.0f;
	const int count = BuildAimPoints( ent, eye, height, zMin, zMax,
		needVisible && Cv( c_multipoint, 1.0f ) != 0.0f, haveBone ? bone : nullptr, pts, kMaxPoints );

	bool chosen = false;
	for( int k = 0; k < count && !chosen; k++ )
	{
		if( !AimMath::IsFinite3( pts[k] ) )
			continue;
		if( needVisible && !IsVisible( eye, pts[k], ent->index ) )
			continue;
		point[0] = pts[k][0];
		point[1] = pts[k][1];
		point[2] = pts[k][2];
		if( Cv( c_predict, 0.0f ) > 0.0f && ent->index >= 1 && ent->index <= MAX_PLAYERS )
		{
			const PredictTrack &t = g_predict[ent->index];
			if( t.valid && now - t.time < 0.25f )
			{
				const float lead = AimMath::Clamp( Cv( c_predict, 0.0f ), 0.0f, 0.3f );
				float vx = t.vel[0], vy = t.vel[1];
				const float sp = std::sqrt( vx * vx + vy * vy );
				if( sp > kPredictMaxSpeed )
				{
					vx *= kPredictMaxSpeed / sp;
					vy *= kPredictMaxSpeed / sp;
				}
				point[0] += vx * lead;
				point[1] += vy * lead;
			}
		}
		if( !preAim )
		{
			const float leftover = 1.0f - AimMath::Clamp( Cv( c_rcs, 1.0f ), 0.0f, 1.0f );
			point[2] -= Cv( c_head_drop, 0.0f ) * leftover * AimMath::Clamp( punchDeg / 3.0f, 0.0f, 1.0f );
		}
		chosen = true;
	}
	if( !chosen )
		return false;

	float angles[3];
	if( !AimMath::DirectionToAngles( eye, point, angles ) )
		return false;
	out.index = ent->index;
	out.error[0] = AimMath::NormalizeAngle( angles[0] - gunAngles[0] );
	out.error[1] = AimMath::NormalizeAngle( angles[1] - gunAngles[1] );
	const float yawScaled = out.error[1] * std::cos( gunAngles[0] / AimMath::kRadToDeg );
	out.errorDeg = std::sqrt( out.error[0] * out.error[0] + yawScaled * yawScaled );

	const float baseFov = preAim ? Cv( c_pre_fov, 12.0f ) : Cv( c_fov, 10.0f );
	const float cone = baseFov * AimMath::Clamp( 600.0f / ( out.distance + 1.0f ), 0.5f, 2.0f );
	if( out.errorDeg > cone )
		return false;

	return true;
}

bool FindTarget( cl_entity_t *me, const float eye[3], const float gunAngles[3], float punchDeg, bool preAim, Target &best )
{
	PlayerTraceScope traceScope( me );

	const bool lockOn = Cv( c_lock, 1.0f ) != 0.0f;
	const float margin = AimMath::Clamp( Cv( c_lock_margin, 3.0f ), 0.0f, 45.0f );
	bool found = false, lockedFound = false;
	Target locked;
	const int maxClients = gEngfuncs.GetMaxClients();
	for( int i = 1; i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		Target t;
		if( !ent || !EvaluateEntity( me, ent, eye, gunAngles, punchDeg, preAim, t ) )
			continue;
		if( lockOn && t.index == s.target )
		{
			locked = t;
			lockedFound = true;
		}
		if( !found || t.errorDeg < best.errorDeg )
		{
			best = t;
			found = true;
		}
	}
	if( lockedFound && best.errorDeg >= locked.errorDeg - margin )
		best = locked;
	return found;
}

int ShotHitsEnemy( cl_entity_t *me, const float eye[3], const float shotAngles[3] )
{
	const float range = Cv( c_range, 0.0f );
	const float reach = range > 0.0f ? range : kTriggerReach;
	float fwd[3];
	AimMath::AngleToForward( shotAngles, fwd );
	float end[3] = { eye[0] + fwd[0] * reach, eye[1] + fwd[1] * reach, eye[2] + fwd[2] * reach };
	if( !AimMath::IsFinite3( end ) )
		return 0;

	pmtrace_t tr;
	PlayerTraceScope traceScope( me );
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 );
	gEngfuncs.pEventAPI->EV_PlayerTrace( const_cast<float *>( eye ), end, PM_STUDIO_BOX, -1, &tr );
	if( tr.fraction >= 1.0f )
		return 0;

	const int maxClients = gEngfuncs.GetMaxClients();
	const int idx = gEngfuncs.pEventAPI->EV_IndexFromTrace( &tr );
	if( idx < 1 || idx > maxClients )
		return 0;
	if( !IsValidTarget( me, gEngfuncs.GetEntityByIndex( idx ), maxClients, Cv( c_teamcheck, 1.0f ) != 0.0f ) )
		return 0;
	return idx;
}

void ApplyTriggerbot( usercmd_s *cmd )
{
	if( Cv( c_triggerbot, 0.0f ) == 0.0f || !WeaponAllowsAssist() )
	{
		g_triggerPhase = 0;
		g_trigTarget = 0;
		g_trigStartTime = 0.0f;
		return;
	}
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	float eye[3];
	if( !me || !GetEyePosition( me, eye ) )
	{
		g_triggerPhase = 0;
		g_trigTarget = 0;
		g_trigStartTime = 0.0f;
		return;
	}

	const float *cmdAngles = (const float *)cmd->viewangles;
	const float shot[3] = { cmdAngles[0] + s.punch[0], AimMath::NormalizeAngle( cmdAngles[1] + s.punch[1] ), 0.0f };
	const int hitIdx = AimMath::IsFinite3( shot ) ? ShotHitsEnemy( me, eye, shot ) : 0;
	if( hitIdx <= 0 )
	{
		g_triggerPhase = 0;
		g_trigTarget = 0;
		g_trigStartTime = 0.0f;
		return;
	}

	const float now = gEngfuncs.GetClientTime();
	if( hitIdx != g_trigTarget )
	{
		g_trigTarget = hitIdx;
		g_trigStartTime = now;
		const float base = AimMath::Clamp( Cv( c_trig_delay, 0.12f ), 0.04f, 0.4f );
		const float jit = AimMath::Clamp( Cv( c_trig_jitter, 0.02f ), 0.0f, 0.08f );
		g_trigDelay = AimMath::Clamp( base + TrigJitter() * jit, 0.04f, 0.45f );
	}

	if( now - g_trigStartTime < g_trigDelay )
	{
		g_triggerPhase = 0;
		return;
	}

	cmd->buttons |= IN_ATTACK;
	g_triggerPhase = 1;
}
} // namespace

void AimAssist_Init()
{
	c_mode = CVAR_CREATE( "aim_mode", "0", FCVAR_ARCHIVE );
	c_fov = CVAR_CREATE( "aim_fov", "10", FCVAR_ARCHIVE );
	c_range = CVAR_CREATE( "aim_range", "0", FCVAR_ARCHIVE );
	c_time = CVAR_CREATE( "aim_time", "0.10", FCVAR_ARCHIVE );
	c_maxspeed = CVAR_CREATE( "aim_maxspeed", "120", FCVAR_ARCHIVE );
	c_height = CVAR_CREATE( "aim_height", "0.85", FCVAR_ARCHIVE );
	c_chest = CVAR_CREATE( "aim_chest", "0.70", FCVAR_ARCHIVE );
	c_zone = CVAR_CREATE( "aim_zone", "1.0", FCVAR_ARCHIVE );
	c_rcs = CVAR_CREATE( "aim_recoil", "1.0", FCVAR_ARCHIVE );
	c_userspeed = CVAR_CREATE( "aim_user_speed", "90", FCVAR_ARCHIVE );
	c_near = CVAR_CREATE( "aim_dist_near", "500", FCVAR_ARCHIVE );
	c_far = CVAR_CREATE( "aim_dist_far", "1500", FCVAR_ARCHIVE );
	c_pre = CVAR_CREATE( "aim_preaim", "1", FCVAR_ARCHIVE );
	c_pre_range = CVAR_CREATE( "aim_preaim_range", "800", FCVAR_ARCHIVE );
	c_pre_fov = CVAR_CREATE( "aim_preaim_fov", "12", FCVAR_ARCHIVE );
	c_pre_time = CVAR_CREATE( "aim_preaim_time", "0.35", FCVAR_ARCHIVE );
	c_pre_speed = CVAR_CREATE( "aim_preaim_speed", "12", FCVAR_ARCHIVE );
	c_pre_zone = CVAR_CREATE( "aim_preaim_zone", "0.4", FCVAR_ARCHIVE );
	c_teamcheck = CVAR_CREATE( "aim_teamcheck", "1", FCVAR_ARCHIVE );
	c_visible = CVAR_CREATE( "aim_visible", "1", FCVAR_ARCHIVE );
	c_friction = CVAR_CREATE( "aim_friction", "0", FCVAR_ARCHIVE );
	c_friction_min = CVAR_CREATE( "aim_friction_min", "0.6", FCVAR_ARCHIVE );
	c_predict = CVAR_CREATE( "aim_predict", "0", FCVAR_ARCHIVE );
	c_head_drop = CVAR_CREATE( "aim_head_drop", "0", FCVAR_ARCHIVE );
	c_usebones = CVAR_CREATE( "aim_usebones", "1", FCVAR_ARCHIVE );
	c_multipoint = CVAR_CREATE( "aim_multipoint", "1", FCVAR_ARCHIVE );
	c_weaponfilter = CVAR_CREATE( "aim_weaponfilter", "1", FCVAR_ARCHIVE );
	c_sniper = CVAR_CREATE( "aim_sniper", "1", FCVAR_ARCHIVE );
	c_lock = CVAR_CREATE( "aim_lock", "1", FCVAR_ARCHIVE );
	c_lock_margin = CVAR_CREATE( "aim_lock_margin", "3", FCVAR_ARCHIVE );
	c_triggerbot = CVAR_CREATE( "aim_triggerbot", "0", FCVAR_ARCHIVE );
	c_trig_delay = CVAR_CREATE( "aim_trig_delay", "0.12", FCVAR_ARCHIVE );
	c_trig_jitter = CVAR_CREATE( "aim_trig_jitter", "0.02", FCVAR_ARCHIVE );
	c_esp = CVAR_CREATE( "esp", "0", FCVAR_ARCHIVE );
	c_esp_name = CVAR_CREATE( "esp_name", "1", FCVAR_ARCHIVE );
	c_esp_dist = CVAR_CREATE( "esp_dist", "1", FCVAR_ARCHIVE );
	c_esp_team = CVAR_CREATE( "esp_team", "0", FCVAR_ARCHIVE );
	c_esp_range = CVAR_CREATE( "esp_range", "0", FCVAR_ARCHIVE );
	c_debug = CVAR_CREATE( "aim_debug", "0", FCVAR_ARCHIVE );
}

void AimAssist_SetPunch( const float *punchangle )
{
	for( int i = 0; i < 3; i++ )
	{
		const float v = punchangle ? punchangle[i] : 0.0f;
		s.punch[i] = std::isfinite( v ) ? AimMath::Clamp( v, -45.0f, 45.0f ) : 0.0f;
	}
}

namespace
{
void ApplyAim( float frametime, int active, usercmd_s *cmd )
{
	s.lookScale = 1.0f;
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !active || !cmd || !me || Cv( c_mode, 0.0f ) == 0.0f || CL_IsDead() || g_iUser1
		|| me->index < 1 || me->index > MAX_PLAYERS || !( frametime > 0.0f ) )
	{
		Reset();
		return;
	}

	float view[3] = { cmd->viewangles[0], cmd->viewangles[1], cmd->viewangles[2] };
	if( !AimMath::IsFinite3( view ) )
	{
		Reset();
		return;
	}

	float userPitch = 0.0f, userYaw = 0.0f;
	if( s.haveLast )
	{
		userPitch = AimMath::NormalizeAngle( view[0] - s.lastOut[0] );
		userYaw = AimMath::NormalizeAngle( view[1] - s.lastOut[1] );
	}

	const bool shooting = ( cmd->buttons & IN_ATTACK ) != 0 || s.triggerOn
		|| ( Cv( c_sniper, 1.0f ) != 0.0f && WeaponIsSniper() );
	const float punchDeg = std::sqrt( s.punch[0] * s.punch[0] + s.punch[1] * s.punch[1] );

	float eye[3];
	const bool haveEye = GetEyePosition( me, eye );

	if( shooting && s.target )
		s.rcsLatched = true;
	else if( !shooting && punchDeg < 0.05f )
		s.rcsLatched = false;
	const float rcs = s.rcsLatched ? AimMath::Clamp( Cv( c_rcs, 1.0f ), 0.0f, 1.0f ) : 0.0f;
	for( int i = 0; i < 2; i++ )
	{
		const float want = s.punch[i] * rcs;
		view[i] -= want - s.applied[i];
		s.applied[i] = want;
	}

	const float gun[3] = { view[0] + s.punch[0], view[1] + s.punch[1], 0.0f };

	const bool preAim = !shooting;
	const bool wanted = WeaponAllowsAssist() && ( shooting || Cv( c_pre, 1.0f ) != 0.0f );

	Target target;
	const bool found = wanted && haveEye && FindTarget( me, eye, gun, punchDeg, preAim, target );
	if( !found || target.index != s.target )
		s.velocity[0] = s.velocity[1] = 0.0f;
	s.target = found ? target.index : 0;
	s.wasPreAim = preAim;

	const float userSpeed = std::sqrt( userPitch * userPitch + userYaw * userYaw ) / frametime;
	float taken = AimMath::Clamp( userSpeed / AimMath::Clamp( Cv( c_userspeed, 90.0f ), 1.0f, 2000.0f ), 0.0f, 1.0f );
	if( found && userPitch * target.error[0] + userYaw * target.error[1] > 0.0f )
		taken *= 0.3f;
	s.release = taken > s.release ? taken : AimMath::Clamp( s.release - frametime * 4.0f, taken, 1.0f );

	if( found )
	{
		const float zoneSize = preAim ? Cv( c_pre_zone, 0.4f ) : Cv( c_zone, 1.0f );
		const float zone = AimMath::AngularRadius( kHeadRadius, target.distance ) * AimMath::Clamp( zoneSize, 0.0f, 5.0f );
		const float smoothTime = preAim ? Cv( c_pre_time, 0.35f ) : Cv( c_time, 0.10f );
		const float speedCap = preAim ? Cv( c_pre_speed, 12.0f ) : Cv( c_maxspeed, 120.0f );
		const float weight = AimMath::ZoneWeight( target.errorDeg, zone ) * ( 1.0f - s.release );
		const float maxStep = AimMath::Clamp( speedCap, 1.0f, 2000.0f ) * frametime;

		for( int i = 0; i < 2; i++ )
		{
			s.velocity[i] *= 1.0f - s.release;
			float step = AimMath::SpringStep( target.error[i] * weight, s.velocity[i], smoothTime, frametime );
			view[i] += AimMath::Clamp( step, -maxStep, maxStep );
		}

		if( Cv( c_friction, 0.0f ) != 0.0f && target.errorDeg < zone * 3.0f )
			s.lookScale = AimMath::Clamp( Cv( c_friction_min, 0.6f ), 0.1f, 1.0f );
	}

	view[0] = AimMath::Clamp( view[0], -AimMath::kMaxPitch, AimMath::kMaxPitch );
	view[1] = AimMath::NormalizeAngle( view[1] );
	s.lastOut[0] = view[0];
	s.lastOut[1] = view[1];
	s.haveLast = true;

	cmd->viewangles[0] = view[0];
	cmd->viewangles[1] = view[1];
	gEngfuncs.SetViewAngles( view );
}
} // namespace

void AimAssist_PostCreateMove( float frametime, int active, usercmd_s *cmd )
{
	ApplyAim( frametime, active, cmd );

	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !active || !cmd || !me || CL_IsDead() || g_iUser1
		|| me->index < 1 || me->index > MAX_PLAYERS )
	{
		s.triggerOn = false;
		g_triggerPhase = 0;
		g_trigTarget = 0;
		g_trigStartTime = 0.0f;
		return;
	}
	const bool held = ( cmd->buttons & IN_ATTACK ) != 0;
	ApplyTriggerbot( cmd );
	s.triggerOn = !held && ( ( cmd->buttons & IN_ATTACK ) != 0 || g_triggerPhase != 0 );
}

float AimAssist_LookScale()
{
	return s.lookScale;
}

void AimAssist_SetWeapon( const char *classname )
{
	if( !classname || classname[0] == '\0' || std::strlen( classname ) >= sizeof( g_weaponName ) )
	{
		g_weaponName[0] = '\0';
		return;
	}
	if( Cv( c_debug, 0.0f ) != 0.0f && std::strcmp( classname, g_weaponName ) != 0 )
	{
		char text[128];
		snprintf( text, sizeof( text ), "aim: weapon %s (%s)\n", classname, NameInList( classname, kNonGunNames, kNonGunCount ) ? "not a gun" : "gun" );
		gEngfuncs.pfnConsolePrint( text );
	}
	snprintf( g_weaponName, sizeof( g_weaponName ), "%s", classname );
}

void AimAssist_CaptureHitboxes( int entIndex, const void *studioHeader, const float *boneTransform )
{
	if( entIndex < 1 || entIndex > MAX_PLAYERS || !studioHeader || !boneTransform )
		return;
	if( !HitGroupsConfigured() )
	{
		WarnOnce( g_warnedHitgroup, "aim_bone: hitgroup ids are not configured (see kHitGroup* in aim_assist.cpp), using hull points\n" );
		return;
	}

	const studiohdr_t *hdr = (const studiohdr_t *)studioHeader;
	if( hdr->numhitboxes <= 0 || hdr->numhitboxes > kMaxHitboxes || hdr->hitboxindex <= 0 )
		return;
	if( hdr->numbones <= 0 || hdr->numbones > MAXSTUDIOBONES )
		return;

	const mstudiobbox_t *boxes = (const mstudiobbox_t *)( (const unsigned char *)hdr + hdr->hitboxindex );

	HitboxSnapshot snap;
	std::memset( &snap, 0, sizeof( snap ) );
	bool any = false;
	for( int i = 0; i < hdr->numhitboxes; i++ )
	{
		const mstudiobbox_t &b = boxes[i];
		int slot = -1;
		if( b.group == kHitGroupHead )
			slot = 0;
		else if( b.group == kHitGroupChest )
			slot = 1;
		else if( b.group == kHitGroupStomach )
			slot = 2;
		if( slot < 0 || snap.valid[slot] )
			continue;
		if( b.bone < 0 || b.bone >= hdr->numbones )
			continue;

		const float cx = ( b.bbmin[0] + b.bbmax[0] ) * 0.5f;
		const float cy = ( b.bbmin[1] + b.bbmax[1] ) * 0.5f;
		const float cz = ( b.bbmin[2] + b.bbmax[2] ) * 0.5f;
		const float *m = boneTransform + b.bone * 12;
		float w[3];
		for( int r = 0; r < 3; r++ )
			w[r] = m[r * 4 + 0] * cx + m[r * 4 + 1] * cy + m[r * 4 + 2] * cz + m[r * 4 + 3];
		if( !AimMath::IsFinite3( w ) )
			continue;

		snap.pos[slot][0] = w[0];
		snap.pos[slot][1] = w[1];
		snap.pos[slot][2] = w[2];
		snap.valid[slot] = true;
		any = true;
	}
	if( !any )
		return;

	snap.time = gEngfuncs.GetClientTime();
	g_hitboxes[entIndex] = snap;
	g_everCaptured = true;
}

void AimAssist_DrawESP()
{
	if( Cv( c_esp, 0.0f ) == 0.0f || CL_IsDead() )
		return;
	cl_entity_t *me = gEngfuncs.GetLocalPlayer();
	if( !me || me->index < 1 || me->index > MAX_PLAYERS )
		return;
	float eye[3];
	if( !GetEyePosition( me, eye ) )
		return;

	UpdateEspCache( me );

	const int maxClients = gEngfuncs.GetMaxClients();
	const int myTeam = g_PlayerExtraInfo[me->index].teamnumber;
	const bool showTeam = Cv( c_esp_team, 0.0f ) != 0.0f;
	const bool showName = Cv( c_esp_name, 1.0f ) != 0.0f;
	const bool showDist = Cv( c_esp_dist, 1.0f ) != 0.0f;
	const float range = Cv( c_esp_range, 0.0f );
	const int thick = ScreenHeight >= 900 ? 2 : 1;
	const bool myTeamKnown = MyTeamKnown( me );
	const float now = gEngfuncs.GetClientTime();

	PlayerTraceScope traceScope( me );

	for( int i = 1; i < kMaxScanEntities && i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		if( i == me->index )
			continue;

		cl_entity_t *ent = gEngfuncs.GetEntityByIndex( i );
		EspCacheEntry &cache = g_espCache[i];

		float origin[3];
		float zMin, zMax;
		int team;
		bool fromCache = false;

		if( ent && ent->player
			&& ent->curstate.messagenum >= me->curstate.messagenum
			&& ent->curstate.modelindex != 0
			&& !( ent->curstate.effects & EF_NODRAW )
			&& !ent->curstate.spectator
			&& ent->curstate.solid != SOLID_NOT
			&& !g_PlayerExtraInfo[i].dead )
		{
			origin[0] = ent->origin[0];
			origin[1] = ent->origin[1];
			origin[2] = ent->origin[2];
			zMin = ent->curstate.mins[2];
			zMax = ent->curstate.maxs[2];
			if( !std::isfinite( zMin ) || !std::isfinite( zMax ) || zMax - zMin < 1.0f )
			{
				const bool ducking = ent->curstate.usehull == 1;
				zMin = ducking ? kDuckMinZ : kStandMinZ;
				zMax = ducking ? kDuckMaxZ : kStandMaxZ;
			}
			team = g_PlayerExtraInfo[i].teamnumber;
		}
		else if( cache.valid && cache.wasAlive && ( now - cache.lastUpdate ) <= kEspCacheMaxAge )
		{
			const float dt = now - cache.lastUpdate;
			origin[0] = cache.origin[0] + cache.velocity[0] * dt;
			origin[1] = cache.origin[1] + cache.velocity[1] * dt;
			origin[2] = cache.origin[2] + cache.velocity[2] * dt;
			zMin = cache.zMin;
			zMax = cache.zMax;
			team = cache.team;
			fromCache = true;
		}
		else
		{
			if( cache.valid && ( now - cache.lastUpdate ) > kEspCacheMaxAge )
				cache.valid = false;
			continue;
		}

		if( g_PlayerExtraInfo[i].dead )
		{
			cache.valid = false;
			continue;
		}

		if( myTeamKnown && team != TEAM_TERRORIST && team != TEAM_CT )
			continue;
		const bool mate = myTeamKnown && team == myTeam;
		if( mate && !showTeam )
			continue;

		float top[3] = { origin[0], origin[1], origin[2] + zMax };
		float bot[3] = { origin[0], origin[1], origin[2] + zMin };
		if( !AimMath::IsFinite3( top ) )
			continue;

		const float dx = origin[0] - eye[0], dy = origin[1] - eye[1], dz = origin[2] - eye[2];
		const float dist = std::sqrt( dx * dx + dy * dy + dz * dz );
		if( range > 0.0f && dist > range )
			continue;

		float st[3], sb[3];
		if( gEngfuncs.pTriAPI->WorldToScreen( top, st ) || gEngfuncs.pTriAPI->WorldToScreen( bot, sb ) )
			continue;
		const float ty = YPROJECT( st[1] ), by = YPROJECT( sb[1] );
		const float cx = XPROJECT( ( st[0] + sb[0] ) * 0.5f );
		const float h = by - ty;
		if( !std::isfinite( h ) || h < 2.0f || h > ScreenHeight * 4.0f )
			continue;
		const float w = h * 0.45f;
		const int x0 = (int)( cx - w * 0.5f ), y0 = (int)ty, bw = (int)w, bh = (int)h;
		if( x0 > ScreenWidth || x0 + bw < 0 || y0 > ScreenHeight || y0 + bh < 0 )
			continue;

		int r = 255, g = 40, b = 40;
		if( mate )
		{
			r = 60; g = 140; b = 255;
		}
		else if( !fromCache )
		{
			float mid[3] = { origin[0], origin[1], origin[2] + ( zMin + zMax ) * 0.5f };
			if( IsVisible( eye, mid, i ) )
			{
				r = 255; g = 220; b = 40;
			}
		}

		FillRGBA( x0, y0, bw, thick, r, g, b, 255 );
		FillRGBA( x0, y0 + bh - thick, bw, thick, r, g, b, 255 );
		FillRGBA( x0, y0, thick, bh, r, g, b, 255 );
		FillRGBA( x0 + bw - thick, y0, thick, bh, r, g, b, 255 );

		if( showName || showDist )
		{
			char text[96];
			const char *name = g_PlayerInfoList[i].name;
			if( !name )
				name = "";
			if( showName && showDist )
				snprintf( text, sizeof( text ), "%s  %d", name, (int)dist );
			else if( showName )
				snprintf( text, sizeof( text ), "%s", name );
			else
				snprintf( text, sizeof( text ), "%d", (int)dist );
			gEngfuncs.pfnDrawSetTextColor( r / 255.0f, g / 255.0f, b / 255.0f );
			gEngfuncs.pfnDrawConsoleString( x0, y0 - 14, text );
		}
	}
}
