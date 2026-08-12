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

	synchronized boolean requestStart()
	{
		if (state != State.IDLE)
			return false;
		state = State.REQUESTING_CONSENT;
		detail = "waiting for system capture consent";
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

	synchronized boolean recordingStarted()
	{
		if (state != State.STARTING)
			return false;
		state = State.RECORDING;
		detail = "recording";
		return true;
	}

	synchronized boolean requestStop(String reason)
	{
		if (state == State.IDLE || state == State.STOPPING)
			return false;
		state = State.STOPPING;
		detail = reason;
		return true;
	}

	synchronized void stopped(String reason)
	{
		state = State.IDLE;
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
}
