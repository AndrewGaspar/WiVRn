package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrTakePermissionTest
{
	private static HypxrTakePermission.Decision decide(boolean cameras, boolean mic,
	                                                   HypxrTakePermission.State state, boolean prompted)
	{
		return HypxrTakePermission.decide(cameras, mic, state, prompted);
	}

	@Test
	public void aTakeThatWantsNoCamerasNeedsNoPermission()
	{
		for (HypxrTakePermission.State state: HypxrTakePermission.State.values())
			assertEquals(HypxrTakePermission.Action.PROCEED, decide(false, true, state, false).action);
	}

	@Test
	public void aGrantedPermissionProceeds()
	{
		assertEquals(HypxrTakePermission.Action.PROCEED,
			decide(true, false, HypxrTakePermission.State.GRANTED, false).action);
		assertEquals(HypxrTakePermission.Action.PROCEED,
			decide(true, false, HypxrTakePermission.State.GRANTED, true).action);
	}

	@Test
	public void aMissingPermissionIsAskedForExactlyOnce()
	{
		HypxrTakePermission.Decision first = decide(true, false, HypxrTakePermission.State.MISSING, false);
		assertEquals(HypxrTakePermission.Action.PROMPT, first.action);
		assertTrue(first.detail, first.detail.contains("waiting"));

		// After the wearer has answered and the permission is still missing,
		// asking again would loop forever in front of somebody who already said
		// no.
		HypxrTakePermission.Decision second = decide(true, false, HypxrTakePermission.State.MISSING, true);
		assertEquals(HypxrTakePermission.Action.FAIL, second.action);
		assertTrue(second.detail, second.detail.contains(HypxrTakePermission.PERMISSION));
	}

	@Test
	public void aDeniedCameraStillLetsTheMicrophoneRecord()
	{
		HypxrTakePermission.Decision decision = decide(true, true, HypxrTakePermission.State.MISSING, true);
		assertEquals(HypxrTakePermission.Action.WITHOUT_CAMERAS, decision.action);
		assertTrue(decision.detail, decision.detail.contains("microphone only"));
	}

	@Test
	public void anOsWithoutThePermissionIsNotADenial()
	{
		// checkSelfPermission cannot tell these apart, and the difference is
		// the whole message: one is a toggle in Horizon's settings, the other
		// is an OS that has never had a passthrough camera API.
		HypxrTakePermission.Decision decision = decide(true, false, HypxrTakePermission.State.UNSUPPORTED, false);
		assertEquals(HypxrTakePermission.Action.FAIL, decision.action);
		assertTrue(decision.detail, decision.detail.contains("v74"));

		HypxrTakePermission.Decision degraded = decide(true, true, HypxrTakePermission.State.UNSUPPORTED, false);
		assertEquals(HypxrTakePermission.Action.WITHOUT_CAMERAS, degraded.action);
		assertTrue(degraded.detail, degraded.detail.contains("v74"));
	}

	@Test
	public void unsupportedIsNeverPrompted()
	{
		// A prompt for a permission the OS does not define shows nothing and
		// denies instantly, which would look to the wearer like a bug.
		for (boolean mic: new boolean[]{false, true})
		{
			for (boolean prompted: new boolean[]{false, true})
				assertTrue(decide(true, mic, HypxrTakePermission.State.UNSUPPORTED, prompted).action !=
					HypxrTakePermission.Action.PROMPT);
		}
	}

	@Test
	public void bothPermissionsAreAskedForTogether()
	{
		// Meta's Camera2 page says both are required and its overview page says
		// either will do; every Meta sample requests both.
		assertEquals(2, HypxrTakePermission.PERMISSIONS.length);
		assertEquals(HypxrTakePermission.ANDROID_CAMERA_PERMISSION, HypxrTakePermission.PERMISSIONS[0]);
		assertEquals(HypxrTakePermission.PERMISSION, HypxrTakePermission.PERMISSIONS[1]);
		assertEquals("horizonos.permission.HEADSET_CAMERA", HypxrTakePermission.PERMISSION);
	}
}
