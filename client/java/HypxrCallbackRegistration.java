package org.meumeu.wivrn;

final class HypxrCallbackRegistration
{
	private Runnable unregister;
	private RuntimeException failure;

	HypxrCallbackRegistration(Runnable unregister)
	{
		this.unregister = unregister;
	}

	synchronized void clear()
	{
		if (unregister == null)
			return;
		Runnable action = unregister;
		unregister = null;
		try
		{
			action.run();
		}
		catch (RuntimeException e)
		{
			failure = e;
		}
	}

	synchronized boolean active()
	{
		return unregister != null;
	}

	synchronized RuntimeException failure()
	{
		return failure;
	}
}
