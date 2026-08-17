package org.meumeu.wivrn;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HypxrOnceTest
{
	@Test
	public void onlyFirstCallerEnters()
	{
		HypxrOnce once = new HypxrOnce();
		assertTrue(once.enter());
		assertFalse(once.enter());
		assertFalse(once.enter());
	}
}
