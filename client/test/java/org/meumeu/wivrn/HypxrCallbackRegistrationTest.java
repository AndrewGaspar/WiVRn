package org.meumeu.wivrn;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;

import java.util.concurrent.atomic.AtomicInteger;
import org.junit.Test;

public class HypxrCallbackRegistrationTest
{
	@Test
	public void callbackCleanupRunsExactlyOnce()
	{
		AtomicInteger calls = new AtomicInteger();
		HypxrCallbackRegistration registration = new HypxrCallbackRegistration(calls::incrementAndGet);
		assertTrue(registration.active());
		registration.clear();
		registration.clear();
		assertFalse(registration.active());
		assertTrue(calls.get() == 1);
	}

	@Test
	public void cleanupFailureDoesNotLeaveRegistrationActive()
	{
		HypxrCallbackRegistration registration = new HypxrCallbackRegistration(() -> {
			throw new IllegalStateException("fake platform failure");
		});
		registration.clear();
		assertFalse(registration.active());
		assertNotNull(registration.failure());
	}
}
