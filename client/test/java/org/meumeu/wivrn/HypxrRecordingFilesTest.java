package org.meumeu.wivrn;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import java.io.File;
import java.nio.file.Files;
import java.time.Instant;
import java.util.Date;
import org.junit.Test;

public class HypxrRecordingFilesTest
{
	@Test
	public void keepsPartialUntilSuccessfulFinalization() throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-files").toFile();
		HypxrRecordingFiles files = new HypxrRecordingFiles(directory, Date.from(Instant.parse("2026-08-12T12:34:56Z")));
		assertTrue(files.partial.getName().matches("hypxr-20260812-\\d{6}-\\d{3}\\.mp4\\.partial"));
		assertTrue(files.partial.createNewFile());
		assertFalse(files.completed.exists());
		files.finalizeVideo();
		assertFalse(files.partial.exists());
		assertTrue(files.completed.exists());
	}

	@Test
	public void doesNotOverwriteARecordingWithTheSameTimestamp() throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-files").toFile();
		Date now = Date.from(Instant.parse("2026-08-12T12:34:56Z"));
		HypxrRecordingFiles first = new HypxrRecordingFiles(directory, now);
		assertTrue(first.partial.createNewFile());
		HypxrRecordingFiles second = new HypxrRecordingFiles(directory, now);
		assertFalse(first.partial.equals(second.partial));
		assertTrue(second.partial.getName().endsWith("-1.mp4.partial"));
	}

	@Test(expected = java.io.IOException.class)
	public void missingPartialCannotPretendToFinalize() throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-files").toFile();
		new HypxrRecordingFiles(directory, new Date()).finalizeVideo();
	}
}
