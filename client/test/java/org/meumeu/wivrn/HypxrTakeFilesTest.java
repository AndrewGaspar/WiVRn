package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import java.io.File;
import java.nio.file.Files;
import java.time.Instant;
import java.util.Date;
import org.junit.Test;

public class HypxrTakeFilesTest
{
	private static final Date WHEN = Date.from(Instant.parse("2026-08-17T10:11:12Z"));

	@Test
	public void namesMatchWhatTheHostIsAllowedToAskFor()throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-take").toFile();
		HypxrTakeFiles files = new HypxrTakeFiles(directory, WHEN);

		// The grammar the transfer whitelist in common/hypxr_recording_name.h
		// enforces. A take whose names drift out of it produces files the host
		// can see and cannot pull, which is worse than not recording them.
		assertTrue(files.id, files.id.matches("hypxrtake-20260817-\\d{6}-\\d{3}"));
		assertEquals(files.id + "-cameras.jsonl", files.cameraRecord.getName());
		assertEquals(files.id + "-cameras.jsonl.partial", files.cameraRecordPartial.getName());
		assertEquals(files.id + "-camL.mp4", files.cameraVideo(HypxrTakeFiles.LEFT).getName());
		assertEquals(files.id + "-camR.mp4", files.cameraVideo(HypxrTakeFiles.RIGHT).getName());
		assertEquals(files.id + "-camL.mp4.partial", files.cameraVideoPartial(HypxrTakeFiles.LEFT).getName());
		assertEquals("cameras/" + files.id + "-camL.mp4", files.cameraVideoName(HypxrTakeFiles.LEFT));
		assertEquals(files.id + "-cameras.jsonl", files.cameraRecordName());

		// The camera videos are one level down, and only there
		assertEquals("cameras", files.cameraVideo(HypxrTakeFiles.LEFT).getParentFile().getName());
		assertEquals(directory, files.cameraRecord.getParentFile());
	}

	@Test
	public void aSecondTakeInTheSameMillisecondGetsItsOwnName() throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-take").toFile();
		HypxrTakeFiles first = new HypxrTakeFiles(directory, WHEN);
		first.prepareCameraDirectory();
		assertTrue(first.cameraVideoPartial(HypxrTakeFiles.LEFT).createNewFile());

		HypxrTakeFiles second = new HypxrTakeFiles(directory, WHEN);
		assertFalse(first.id.equals(second.id));
		assertTrue(second.id, second.id.endsWith("-1"));
		// And the de-duplicated name is still one the host may ask for
		assertTrue(second.id.matches("hypxrtake-20260817-\\d{6}-\\d{3}-1"));
	}

	@Test
	public void aFinishedTakeIsNotOverwrittenByALaterOne() throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-take").toFile();
		HypxrTakeFiles first = new HypxrTakeFiles(directory, WHEN);
		assertTrue(first.cameraRecord.createNewFile());
		HypxrTakeFiles second = new HypxrTakeFiles(directory, WHEN);
		assertFalse(first.id.equals(second.id));
	}

	@Test
	public void anExplicitIdIsHonoured() throws Exception
	{
		// The client names the take when it asks for one, so the microphone
		// files it writes in its own process carry the same name as the camera
		// files the recorder process writes.
		File directory = Files.createTempDirectory("hypxr-take").toFile();
		HypxrTakeFiles files = new HypxrTakeFiles(directory, "hypxrtake-20260817-101112-004");
		assertEquals("hypxrtake-20260817-101112-004-cameras.jsonl", files.cameraRecord.getName());
		assertEquals("cameras/hypxrtake-20260817-101112-004-camR.mp4", files.cameraVideoName(HypxrTakeFiles.RIGHT));
	}

	@Test
	public void finalizingRenamesThePartialAway() throws Exception
	{
		File directory = Files.createTempDirectory("hypxr-take").toFile();
		HypxrTakeFiles files = new HypxrTakeFiles(directory, WHEN);
		files.prepareCameraDirectory();
		File partial = files.cameraVideoPartial(HypxrTakeFiles.LEFT);
		assertTrue(partial.createNewFile());
		HypxrTakeFiles.finalizeFile(partial, files.cameraVideo(HypxrTakeFiles.LEFT));
		assertFalse(partial.exists());
		assertTrue(files.cameraVideo(HypxrTakeFiles.LEFT).exists());
	}
}
