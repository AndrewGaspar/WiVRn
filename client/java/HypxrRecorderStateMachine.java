package org.meumeu.wivrn;

final class HypxrRecorderStateMachine
{
	enum State
	{
		IDLE,
		REQUESTING_CONSENT,
		STARTING,
		RECORDING,
		STOPPING
	}

	enum Result
	{
		OK,
		REJECTED,
		INTERNAL_ERROR
	}

	static final class Snapshot
	{
		final State state;
		final Result result;
		final String detail;
		final String output;

		Snapshot(State state, Result result, String detail, String output)
		{
			this.state = state;
			this.result = result;
			this.detail = detail;
			this.output = output;
		}
	}

	private State state = State.IDLE;
	private Result result = Result.OK;
	private String detail = "ready";
	private String output;
	private State stateBeforeStop;
	private Result resultBeforeStop;
	private String detailBeforeStop;

	synchronized boolean requestStart()
	{
		if (state != State.IDLE)
			return false;
		state = State.REQUESTING_CONSENT;
		result = Result.OK;
		detail = "waiting for system capture consent";
		output = null;
		return true;
	}

	synchronized boolean cancelStart(String reason)
	{
		if (state != State.REQUESTING_CONSENT)
			return false;
		state = State.IDLE;
		result = Result.INTERNAL_ERROR;
		detail = reason;
		return true;
	}

	synchronized boolean consentResult(boolean granted)
	{
		if (state != State.REQUESTING_CONSENT)
			return false;
		if (granted)
		{
			state = State.STARTING;
			detail = "starting encoder";
		}
		else
		{
			state = State.IDLE;
			result = Result.REJECTED;
			detail = "consent denied";
		}
		return granted;
	}

	synchronized boolean recordingStarted(String path)
	{
		if (state != State.STARTING)
			return false;
		state = State.RECORDING;
		result = Result.OK;
		detail = "recording";
		output = path;
		return true;
	}

	synchronized boolean recordingStarted()
	{
		return recordingStarted(null);
	}

	synchronized boolean requestStop(String reason)
	{
		if (state == State.IDLE || state == State.STOPPING)
			return false;
		stateBeforeStop = state;
		resultBeforeStop = result;
		detailBeforeStop = detail;
		state = State.STOPPING;
		result = Result.OK;
		detail = reason;
		return true;
	}

	synchronized boolean stopDispatchFailed(String reason)
	{
		if (state != State.STOPPING || stateBeforeStop == null)
			return false;
		state = stateBeforeStop;
		result = resultBeforeStop;
		detail = detailBeforeStop + "; stop dispatch failed: " + reason;
		stateBeforeStop = null;
		resultBeforeStop = null;
		detailBeforeStop = null;
		return true;
	}

	synchronized void stopped(String reason)
	{
		state = State.IDLE;
		result = Result.OK;
		detail = reason;
		stateBeforeStop = null;
		resultBeforeStop = null;
		detailBeforeStop = null;
	}

	synchronized void failed(String reason, String path)
	{
		state = State.IDLE;
		result = Result.INTERNAL_ERROR;
		detail = reason;
		output = path;
		stateBeforeStop = null;
		resultBeforeStop = null;
		detailBeforeStop = null;
	}

	synchronized void stopped(String reason, String path)
	{
		stopped(reason);
		if (path != null)
			output = path;
	}

	/**
	 * Name the output before there is a file, so a caller that has to wait --
	 * for a consent dialog, for a permission -- still learns what to wait for.
	 * A device-side take needs this: its identity is chosen when it is asked
	 * for, and the client writes the take's microphone files in another process
	 * using that same name.
	 */
	synchronized void setOutput(String path)
	{
		output = path;
	}

	/**
	 * Replace the explanation without moving the state. Used when a take starts
	 * with fewer sources than were asked for: the state is still "starting",
	 * but the reason a source is missing must not be lost.
	 */
	synchronized void setDetail(String reason)
	{
		if (reason != null)
			detail = reason;
	}

	synchronized State state()
	{
		return state;
	}

	synchronized String detail()
	{
		return detail;
	}

	synchronized Result result()
	{
		return result;
	}

	synchronized String output()
	{
		return output;
	}

	synchronized Snapshot snapshot()
	{
		return new Snapshot(state, result, detail, output);
	}

	synchronized void recoverIdle(String reason, String path, Result recoveredResult)
	{
		if (state != State.IDLE || !"ready".equals(detail))
			return;
		result = recoveredResult;
		detail = reason;
		output = path;
	}
}
