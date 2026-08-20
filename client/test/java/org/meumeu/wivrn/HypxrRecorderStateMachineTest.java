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
		assertEquals(HypxrRecorderStateMachine.Result.REJECTED, state.result());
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
		state.failed("failed: encoder", "capture.mp4.partial");
		HypxrRecorderStateMachine.Snapshot failure = state.snapshot();
		assertEquals(HypxrRecorderStateMachine.State.IDLE, failure.state);
		assertEquals(HypxrRecorderStateMachine.Result.INTERNAL_ERROR, failure.result);
		assertEquals("failed: encoder", failure.detail);
		assertEquals("capture.mp4.partial", failure.output);
		assertTrue(state.requestStart());
		assertEquals(HypxrRecorderStateMachine.Result.OK, state.result());
	}

	@Test
	public void failedConsentLaunchRollsBackOnlyPendingStart()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertTrue(state.cancelStart("launch failed"));
		assertEquals(HypxrRecorderStateMachine.State.IDLE, state.state());
		assertEquals("launch failed", state.detail());
		assertFalse(state.cancelStart("duplicate rollback"));
	}

	@Test
	public void outputTracksCurrentRecordingAndFinalFile()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertTrue(state.consentResult(true));
		assertTrue(state.recordingStarted("capture.mp4.partial"));
		assertEquals("capture.mp4.partial", state.output());
		state.stopped("stopped: user", "capture.mp4");
		assertEquals("capture.mp4", state.output());
		assertTrue(state.requestStart());
		assertEquals(null, state.output());
	}

	@Test
	public void processRestartRecoveryCannotOverwriteLiveState()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		state.recoverIdle("interrupted: recorder process restarted", "old.partial", HypxrRecorderStateMachine.Result.INTERNAL_ERROR);
		assertEquals("interrupted: recorder process restarted", state.detail());
		assertEquals(HypxrRecorderStateMachine.Result.INTERNAL_ERROR, state.result());
		assertEquals("old.partial", state.output());
		assertTrue(state.requestStart());
		state.recoverIdle("stale", "stale.mp4", HypxrRecorderStateMachine.Result.OK);
		assertEquals(HypxrRecorderStateMachine.State.REQUESTING_CONSENT, state.state());
		assertEquals(null, state.output());
	}

	@Test
	public void failedStopDispatchRestoresRecordingState()
	{
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertTrue(state.consentResult(true));
		assertTrue(state.recordingStarted("capture.mp4.partial"));
		assertTrue(state.requestStop("host-command"));
		assertTrue(state.stopDispatchFailed("service unavailable"));
		assertEquals(HypxrRecorderStateMachine.State.RECORDING, state.state());
		assertEquals("recording; stop dispatch failed: service unavailable", state.detail());
		assertEquals("capture.mp4.partial", state.output());
	}

	@Test
	public void anOutputCanBeNamedBeforeThereIsAFile()
	{
		// A device-side take is named when it is asked for, so that the client
		// can write its microphone files in another process under the same
		// name -- including while the wearer is still answering a permission
		// dialog.
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		state.setOutput("hypxrtake-20260817-101112-004");
		assertEquals(HypxrRecorderStateMachine.State.REQUESTING_CONSENT, state.state());
		assertEquals("hypxrtake-20260817-101112-004", state.output());

		assertTrue(state.consentResult(true));
		assertEquals("hypxrtake-20260817-101112-004", state.output());
	}

	@Test
	public void anExplanationCanChangeWithoutTheStateChanging()
	{
		// A take that starts with fewer sources than were asked for is still
		// starting; the reason a source is missing must survive to the host.
		HypxrRecorderStateMachine state = new HypxrRecorderStateMachine();
		assertTrue(state.requestStart());
		assertTrue(state.consentResult(true));
		assertEquals(HypxrRecorderStateMachine.State.STARTING, state.state());

		state.setDetail("camera permission was not granted; recording the microphone only");
		assertEquals(HypxrRecorderStateMachine.State.STARTING, state.state());
		assertEquals("camera permission was not granted; recording the microphone only", state.detail());

		state.setDetail(null);
		assertEquals("camera permission was not granted; recording the microphone only", state.detail());
	}
}
