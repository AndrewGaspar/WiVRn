package org.meumeu.wivrn;

final class HypxrRecorderProgress
{
	private long startedAtMs;
	private long firstSampleAtMs;
	private long lastSampleAtMs;
	private long maximumGapMs;
	private long sampleCount;

	synchronized void start(long nowMs)
	{
		startedAtMs = nowMs;
		firstSampleAtMs = 0;
		lastSampleAtMs = nowMs;
		maximumGapMs = 0;
		sampleCount = 0;
	}

	synchronized void sample(long nowMs)
	{
		if (sampleCount == 0)
			firstSampleAtMs = nowMs;
		else
			maximumGapMs = Math.max(maximumGapMs, nowMs - lastSampleAtMs);
		lastSampleAtMs = nowMs;
		sampleCount++;
	}

	synchronized boolean stalled(long nowMs, long timeoutMs)
	{
		return startedAtMs != 0 && nowMs - lastSampleAtMs >= timeoutMs;
	}

	synchronized long sampleCount()
	{
		return sampleCount;
	}

	synchronized long firstSampleDelayMs()
	{
		return firstSampleAtMs == 0 ? -1 : firstSampleAtMs - startedAtMs;
	}

	synchronized long lastSampleElapsedMs()
	{
		return sampleCount == 0 ? -1 : lastSampleAtMs - startedAtMs;
	}

	synchronized long maximumGapMs()
	{
		return maximumGapMs;
	}
}
