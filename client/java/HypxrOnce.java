package org.meumeu.wivrn;

import java.util.concurrent.atomic.AtomicBoolean;

final class HypxrOnce
{
	private final AtomicBoolean entered = new AtomicBoolean();

	boolean enter()
	{
		return entered.compareAndSet(false, true);
	}
}
