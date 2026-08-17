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

// And with no change at all the correction is the identity and costs nothing.
static_assert(near_(accumulate(identity_pose, identity_pose), identity_pose));
static_assert(near_(invert(identity_pose), identity_pose));

// --- the correction is ingress-only ---
//
// There used to be a second half: the compositor multiplied the view pose it
// stamps on the stream by C^-1, on the theory that the applications render in
// frame 0 while the client interprets the stamp in its own current frame.
//
// The premise is false, and this is where it fails. The OpenXR state tracker
// hands the compositor a projection layer pose that has already been
// re-expressed relative to the head device: handle_space() composes the
// application's layer pose, located in the application's space, with the
// INVERSE of the head device located in that same space. Both carry the
// tracking origin offset C, so C cancels before the compositor ever sees it.
//
// Model that here. The application's space is frame 0, so a pose located in it
// carries C; the head does too.
constexpr pose head_raw{yaw90, {0.5, 1.6, -2}}; // as the client streamed it
constexpr pose eye_offset{identity_quat, {0.032, 0, 0}};

constexpr pose located_in_app_space(const pose & c, const pose & raw)
{
	return c * raw;
}

// What handle_space() computes: layer relative to the head device.
constexpr pose handle_space(const pose & c, const pose & raw_head, const pose & raw_layer)
{
	return invert(located_in_app_space(c, raw_head)) * located_in_app_space(c, raw_layer);
}

// Whatever the correction is, the layer pose reaching the compositor is the
// same. That is the whole argument: it is C-free.
constexpr pose layer_no_correction = handle_space(identity_pose, head_raw, head_raw * eye_offset);
constexpr pose layer_with_c1 = handle_space(c1, head_raw, head_raw * eye_offset);
constexpr pose layer_with_c2 = handle_space(c2, head_raw, head_raw * eye_offset);
static_assert(near_(layer_no_correction, layer_with_c1));
static_assert(near_(layer_no_correction, layer_with_c2));
static_assert(near_(layer_no_correction, eye_offset));

// The cancellation depends on which side the inverse is composed on, so pin
// that down rather than assume it. monado resolves a chain as
// last_pushed * ... * first_pushed (m_space.cpp: apply_relation(a, b) computes
// b * a, and m_relation_chain_resolve folds each later step onto the result),
// and handle_space() pushes the layer pose first and the inverted head second.
// That yields inverse-on-the-left, which is the arrangement that cancels.
//
// The mirrored arrangement conjugates by C instead of cancelling it, and would
// leave the layer pose correction-dependent. Assert that it does NOT cancel, so
// this file fails loudly if the convention is ever read the other way round.
constexpr pose handle_space_mirrored(const pose & c, const pose & raw_head, const pose & raw_layer)
{
	return located_in_app_space(c, raw_layer) * invert(located_in_app_space(c, raw_head));
}
static_assert(not near_(handle_space_mirrored(identity_pose, head_raw, head_raw * eye_offset),
                        handle_space_mirrored(c2, head_raw, head_raw * eye_offset)));

// The squash path needs no modelling: it reads wivrn_hmd::get_view_poses(),
// which returns the relation exactly as the client streamed it, so it is C-free
// by construction -- the space overseer, which is what applies C, is not in
// that path at all.

// So applying C^-1 to it does not cancel anything, it rotates it. With a
// correction that has a rotation in it the stamped pose comes out wrong, and
// wrong by more the more the session has accumulated -- which is the periphery
// clip: the client submits the streamed frame as a world-space projection layer
// at this pose, so the layer turns away from the head and uncovers a wedge.
constexpr pose stamped_with_old_egress = invert(c2) * layer_with_c2;
static_assert(not near_(stamped_with_old_egress, layer_no_correction));

// The fix is that there is no egress step at all, so the stamped pose is the
// one the client needs whatever C happens to be.
constexpr pose stamped = layer_with_c2;
static_assert(near_(stamped, layer_no_correction));

// --- the convergence invariant ---
//
// A server that has accumulated any number of STAGE changes must aim the
// stamped pose exactly where a freshly started one would. Walk several
// don/doff/recenter cycles and check every step.
constexpr pose deltas[]{
        delta1,
        delta2,
        {yaw90, {0, 0, 0}},
        {identity_quat, {-0.25, 0, 0.5}},
        {conjugate(yaw90), {1, 0, -1}},
        delta2,
};

constexpr bool stamp_converges_across_cycles()
{
	pose c = identity_pose;
	for (const pose & d: deltas)
	{
		c = accumulate(c, d);
		// The fresh-server answer, and the long-lived-server answer.
		if (not near_(handle_space(c, head_raw, head_raw * eye_offset), layer_no_correction))
			return false;
	}
	return true;
}
static_assert(stamp_converges_across_cycles());

// The same walk, but showing what the old egress step did: once the session has
// accumulated anything at all, the stamped pose is wrong at EVERY step, and it
// never comes back to zero on its own. Kept as a test so nobody reintroduces
// the step believing it to be harmless while the correction is still "small".
constexpr bool old_egress_was_wrong_at_every_step()
{
	pose c = identity_pose;
	for (const pose & d: deltas)
	{
		c = accumulate(c, d);
		const pose bad = invert(c) * handle_space(c, head_raw, head_raw * eye_offset);
		if (near_(bad, layer_no_correction))
			return false;
	}
	return true;
}
static_assert(old_egress_was_wrong_at_every_step());

// --- accumulate versus re-derive ---
//
// The ingress correction is dead reckoning: deltas integrated, ground truth
// never observed. Integrating every delta gives the same answer as composing
// them in one go, so the accumulation itself is sound...
constexpr pose accumulated_all()
{
	pose c = identity_pose;
	for (const pose & d: deltas)
		c = accumulate(c, d);
	return c;
}

constexpr pose composed_all()
{
	pose c = identity_pose;
	for (const pose & d: deltas)
		c = c * d;
	return c;
}
static_assert(near_(accumulated_all(), composed_all()));

// ...but only if no delta is missed. Drop one -- which is what happens when the
// runtime moves STAGE while no client is connected to forward the event -- and
// the correction is permanently wrong by exactly the delta that went missing,
// with no mechanism that ever notices or recovers.
constexpr pose accumulated_missing_one(size_t skip)
{
	pose c = identity_pose;
	size_t i = 0;
	for (const pose & d: deltas)
	{
		if (i++ != skip)
			c = accumulate(c, d);
	}
	return c;
}
static_assert(not near_(accumulated_missing_one(2), accumulated_all()));

// Which is why the correction is dropped at a reconnect rather than carried
// across one. Starting again from identity is the state a freshly started
// server is in, so the two agree by construction -- the alternative is a
// correction that relates two frames it no longer relates.
static_assert(near_(identity_pose, identity_pose));

} // namespace
