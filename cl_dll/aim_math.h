// Pure math for the aim assist. No engine or game dependencies, so it can be
// checked in isolation. Coordinate system: Quake/GoldSrc. X forward, Y left,
// Z up, angles in degrees as [pitch, yaw, roll], positive pitch looks DOWN.
#pragma once

#include <cmath>

namespace AimMath
{
constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kMaxPitch = 89.0f;

inline float Clamp( float v, float lo, float hi )
{
	return v < lo ? lo : ( v > hi ? hi : v );
}

inline bool IsFinite3( const float v[3] )
{
	return std::isfinite( v[0] ) && std::isfinite( v[1] ) && std::isfinite( v[2] );
}

// Wraps an angle into [-180, 180). Non-finite input becomes 0.
inline float NormalizeAngle( float a )
{
	if( !std::isfinite( a ) )
		return 0.0f;
	a = std::fmod( a, 360.0f );
	if( a >= 180.0f )
		a -= 360.0f;
	else if( a < -180.0f )
		a += 360.0f;
	return a;
}

inline void AngleToForward( const float angles[3], float out[3] )
{
	const float p = angles[0] / kRadToDeg;
	const float y = angles[1] / kRadToDeg;
	out[0] = std::cos( p ) * std::cos( y );
	out[1] = std::cos( p ) * std::sin( y );
	out[2] = -std::sin( p );
}

// Angles that look from "from" towards "to". Returns false if they coincide.
inline bool DirectionToAngles( const float from[3], const float to[3], float out[3] )
{
	const float dx = to[0] - from[0];
	const float dy = to[1] - from[1];
	const float dz = to[2] - from[2];
	const float horiz = std::sqrt( dx * dx + dy * dy );
	if( horiz * horiz + dz * dz < 1e-4f )
		return false;
	out[0] = -std::atan2( dz, horiz ) * kRadToDeg;
	out[1] = std::atan2( dy, dx ) * kRadToDeg;
	out[2] = 0.0f;
	return true;
}

// Critically damped spring on one angle: eases in, eases out, no overshoot for
// a still target. error = target - current. velocity is state in deg/s.
// Returns how far to move this frame.
inline float SpringStep( float error, float &velocity, float smoothTime, float dt )
{
	if( !std::isfinite( error ) || !std::isfinite( velocity ) || !( dt > 0.0f ) )
	{
		velocity = 0.0f;
		return 0.0f;
	}
	dt = Clamp( dt, 0.0f, 0.1f );
	const float omega = 2.0f / Clamp( smoothTime, 0.01f, 1.0f );
	const float x = -error;
	const float temp = ( velocity + omega * x ) * dt;
	const float decay = std::exp( -omega * dt );
	velocity = ( velocity - omega * temp ) * decay;
	float step = ( x + temp ) * decay - x;
	// Never cross the target.
	if( ( error > 0.0f && step > error ) || ( error < 0.0f && step < error ) )
	{
		step = error;
		velocity = 0.0f;
	}
	return step;
}

// Share of the error to act on. 0 inside the free zone, so the player can move
// the crosshair around on the head; ramps to 1 at twice the zone radius.
inline float ZoneWeight( float errorDeg, float zoneDeg )
{
	if( !( zoneDeg > 0.0f ) )
		return 1.0f;
	return Clamp( ( errorDeg - zoneDeg ) / zoneDeg, 0.0f, 1.0f );
}

// Angular radius in degrees of a sphere of "radius" units at "distance" units.
inline float AngularRadius( float radius, float distance )
{
	return std::atan2( radius, distance > 1.0f ? distance : 1.0f ) * kRadToDeg;
}

// 0 = aim at the head, 1 = aim at the chest. Grows only when the spray is large
// AND the target is far. punchDeg is the size of the current recoil kick.
inline float ChestBlend( float punchDeg, float distance, float nearDist, float farDist )
{
	const float spray = Clamp( ( punchDeg - 1.5f ) / 4.0f, 0.0f, 1.0f );
	const float farness = Clamp( ( distance - nearDist ) / ( farDist > nearDist + 1.0f ? farDist - nearDist : 1.0f ), 0.0f, 1.0f );
	return spray * farness;
}
// Share of the player's own mouse movement that is kept while the crosshair is
// near a target: 1 at and beyond the cone edge, minKeep right on the target.
inline float FrictionKeep( float errorDeg, float coneDeg, float minKeep )
{
	if( !( coneDeg > 0.0f ) || !std::isfinite( errorDeg ) )
		return 1.0f;
	const float ramp = Clamp( 1.0f - errorDeg / coneDeg, 0.0f, 1.0f );
	return 1.0f - ( 1.0f - Clamp( minKeep, 0.1f, 1.0f ) ) * ramp;
}
// Units to lower the head aim point so a small upward miss (recoil left over,
// network delay) still lands inside the head. Full at the head, none at the chest.
inline float HeadDrop( float dropUnits, float chestBlend )
{
	return Clamp( dropUnits, 0.0f, 5.0f ) * ( 1.0f - Clamp( chestBlend, 0.0f, 1.0f ) );
}

// Length in game units of an angle of "deg" degrees seen from "distance" units away.
inline float ArcToUnits( float deg, float distance )
{
	return std::tan( deg / kRadToDeg ) * distance;
}
} // namespace AimMath
