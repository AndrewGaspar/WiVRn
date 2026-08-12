package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrRecorderStateMachineTest
{
	@Test
	public void happyPath()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertEquals(HypxrRecorderStateMachine.State.REQUESTING_CONSENT, state.state());
		assertTrue(state.consentResult(true));
		assertEquals(HypxrRecorderStateMachine.State.STARTING, state.state());
		assertTrue(state.recordingStarted());
		assertEquals(HypxrRecorderStateMachine.State.RECORDING, state.state());
		assertTrue(state.requestStop("user"));
		assertEquals(HypxrRecorderStateMachine.State.STOPPING, state.state());
		state.stopped("stopped: user");
		assertEquals(HypxrRecorderStateMachine.State.IDLE, state.state());
	}

	@Test
	public void denialReturnsToIdleAndCanRetry()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertFalse(state.consentResult(false));
		assertEquals(HypxrRecorderStateMachine.State.IDLE, state.state());
		assertEquals("consent denied", state.detail());
		assertTrue(state.requestStart());
	}

	@Test
	public void duplicateCommandsAreIdempotent()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertFalse(state.requestStop("not-running"));
		assertTrue(state.requestStart());
		assertFalse(state.requestStart());
		assertTrue(state.consentResult(true));
		assertFalse(state.consentResult(true));
		assertTrue(state.requestStop("projection-revoked"));
		assertFalse(state.requestStop("duplicate"));
	}

	@Test
	public void stopDuringConsentRejectsLateGrant()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertTrue(state.requestStop("user"));
		state.stopped("stopped: user");
		assertFalse(state.consentResult(true));
		assertEquals(HypxrRecorderStateMachine.State.IDLE, state.state());
	}

	@Test
	public void setupFailureCanResetState()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertTrue(state.consentResult(true));
		state.stopped("failed: encoder");
		assertEquals(HypxrRecorderStateMachine.State.IDLE, state.state());
		assertTrue(state.requestStart());
	}
}
