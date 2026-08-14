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

	private State state = State.IDLE;
	private String detail = "ready";
	private String output;
	private State stateBeforeStop;
	private String detailBeforeStop;

	synchronized boolean requestStart()
	{
		if (state != State.IDLE)
			return false;
		state = State.REQUESTING_CONSENT;
		detail = "waiting for system capture consent";
		output = null;
		return true;
	}

	synchronized boolean cancelStart(String reason)
	{
		if (state != State.REQUESTING_CONSENT)
			return false;
		state = State.IDLE;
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
			detail = "consent denied";
		}
		return granted;
	}

	synchronized boolean recordingStarted(String path)
	{
		if (state != State.STARTING)
			return false;
		state = State.RECORDING;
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
		detailBeforeStop = detail;
		state = State.STOPPING;
		detail = reason;
		return true;
	}

	synchronized boolean stopDispatchFailed(String reason)
	{
		if (state != State.STOPPING || stateBeforeStop == null)
			return false;
		state = stateBeforeStop;
		detail = detailBeforeStop + "; stop dispatch failed: " + reason;
		stateBeforeStop = null;
		detailBeforeStop = null;
		return true;
	}

	synchronized void stopped(String reason)
	{
		state = State.IDLE;
		detail = reason;
		stateBeforeStop = null;
		detailBeforeStop = null;
	}

	synchronized void stopped(String reason, String path)
	{
		stopped(reason);
		if (path != null)
			output = path;
	}

	synchronized State state()
	{
		return state;
	}

	synchronized String detail()
	{
		return detail;
	}

	synchronized String output()
	{
		return output;
	}

	synchronized void recoverIdle(String reason, String path)
	{
		if (state != State.IDLE || !"ready".equals(detail))
			return;
		detail = reason;
		output = path;
	}
}
