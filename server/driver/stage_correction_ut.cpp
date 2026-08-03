/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

// Compile-time tests for the STAGE correction convention used by
// wivrn_session::operator()(from_headset::reference_space_changed &&), in the
// style of wivrn_serialization_ut.cpp: everything is a static_assert, so simply
// compiling this file runs the tests. It has no monado or OpenXR dependency:
//
//   c++ -std=c++20 -fsyntax-only server/driver/stage_correction_ut.cpp
//
// What is under test is NOT the pose arithmetic itself (that is monado's
// math_pose_transform / math_pose_invert) but the *convention*: given the
// OpenXR definition of poseInPreviousSpace, is the accumulated correction
// composed on the right or on the left, and does its inverse really take a pose
// back into the client's current frame? Getting that backwards produces a
// correction of exactly twice the error instead of zero, and only on a headset,
// so it is worth pinning down here.
//
// The definition everything follows from: for a physically stationary point p,
// with delta = poseInPreviousSpace of a reference space change,
//
//     p_previous = delta * p_new
//
// so delta maps NEW-frame coordinates into PREVIOUS-frame coordinates.

#include <cstddef>

namespace
{

// --- minimal constexpr pose arithmetic (mirrors xrt_pose / math_pose_*) ---

struct quat
{
	double x, y, z, w;
};

struct vec3
{
	double x, y, z;
};

struct pose
{
	quat orientation;
	vec3 position;
};

constexpr quat identity_quat{0, 0, 0, 1};
constexpr pose identity_pose{identity_quat, {0, 0, 0}};

constexpr quat operator*(const quat & a, const quat & b)
{
	return {
	        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
	        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
	        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
	        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
	};
}

constexpr quat conjugate(const quat & q)
{
	return {-q.x, -q.y, -q.z, q.w};
}

constexpr vec3 operator+(const vec3 & a, const vec3 & b)
{
	return {a.x + b.x, a.y + b.y, a.z + b.z};
}

// q * (0, v) * q^-1, for a unit q.
constexpr vec3 rotate(const quat & q, const vec3 & v)
{
	const quat r = q * quat{v.x, v.y, v.z, 0} * conjugate(q);
	return {r.x, r.y, r.z};
}

// transform * p, i.e. math_pose_transform(&transform, &p, &out).
constexpr pose operator*(const pose & transform, const pose & p)
{
	return {
	        transform.orientation * p.orientation,
	        transform.position + rotate(transform.orientation, p.position),
	};
}

// math_pose_invert.
constexpr pose invert(const pose & p)
{
	const quat inv = conjugate(p.orientation);
	const vec3 pos = rotate(inv, p.position);
	return {inv, {-pos.x, -pos.y, -pos.z}};
}

constexpr vec3 apply(const pose & p, const vec3 & v)
{
	return p.position + rotate(p.orientation, v);
}

constexpr double abs_(double d)
{
	return d < 0 ? -d : d;
}

constexpr bool near_(const vec3 & a, const vec3 & b)
{
	// Generous: the point of these tests is convention, not precision, and a
	// wrong convention is off by metres, not by ulps.
	constexpr double eps = 1e-9;
	return abs_(a.x - b.x) < eps and abs_(a.y - b.y) < eps and abs_(a.z - b.z) < eps;
}

constexpr bool near_(const pose & a, const pose & b)
{
	constexpr double eps = 1e-9;
	return near_(a.position, b.position) and
	       abs_(a.orientation.x - b.orientation.x) < eps and
	       abs_(a.orientation.y - b.orientation.y) < eps and
	       abs_(a.orientation.z - b.orientation.z) < eps and
	       abs_(a.orientation.w - b.orientation.w) < eps;
}

// --- sanity checks on the arithmetic itself ---

constexpr double s = 0.7071067811865475244; // sin(45 deg) = cos(45 deg)
constexpr quat yaw90{0, s, 0, s};           // +90 deg about y
constexpr pose delta1{identity_quat, {1, 0, 0}};
constexpr pose delta2{yaw90, {0, 0, 2}};

static_assert(near_(identity_pose * delta1, delta1));
static_assert(near_(delta1 * identity_pose, delta1));
static_assert(near_(delta1 * invert(delta1), identity_pose));
static_assert(near_(invert(delta2) * delta2, identity_pose));
// +90 deg about y takes +x to -z (right-handed, y up).
static_assert(near_(rotate(yaw90, vec3{1, 0, 0}), vec3{0, 0, -1}));

// --- the actual convention tests ---

// The correction we accumulate. C maps the client's CURRENT stage frame to the
// frame the session started in (frame 0); wivrn_session does
//
//     C_new = C_old * delta
//
constexpr pose accumulate(const pose & c, const pose & delta)
{
	return c * delta;
}

// One change. A physically stationary point sitting at p0 in frame 0 is, by the
// definition p_previous = delta * p_new, at the coordinates p1 with
// delta1 * p1 == p0. Feeding a pose through the correction must recover p0.
constexpr pose c1 = accumulate(identity_pose, delta1);
constexpr vec3 p0{3, 1, -4};
constexpr vec3 p1 = apply(invert(delta1), p0); // the same point, in frame 1
static_assert(near_(apply(c1, p1), p0));

// Two changes, with a rotation in the second so a left/right swap cannot pass
// by accident. p2 is the same physical point expressed in frame 2.
constexpr pose c2 = accumulate(c1, delta2);
constexpr vec3 p2 = apply(invert(delta2), p1);
static_assert(near_(apply(c2, p2), p0));

// The wrong order really is wrong: composing on the left does not recover the
// point once a rotation is involved. (If this ever starts failing, the test
// example has gone degenerate and stopped testing anything.)
constexpr pose c2_wrong = delta2 * c1;
static_assert(not near_(apply(c2_wrong, p2), p0));

// The compositor undoes the correction with its inverse before handing view
// poses back to the client, so the round trip must be exactly the identity: a
// pose the applications rendered in frame 0 comes back as its frame-2
// coordinates, which is what the client will interpret it in.
constexpr pose inv_c2 = invert(c2);
static_assert(near_(c2 * inv_c2, identity_pose));
static_assert(near_(apply(inv_c2, p0), p2));

// And with no change at all the correction is the identity and costs nothing.
static_assert(near_(accumulate(identity_pose, identity_pose), identity_pose));
static_assert(near_(invert(identity_pose), identity_pose));

} // namespace
