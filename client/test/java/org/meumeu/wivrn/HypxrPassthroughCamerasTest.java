package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import org.junit.Test;

public class HypxrPassthroughCamerasTest
{
	private static HypxrPassthroughCameras.Candidate candidate(String id, Integer source, Integer position, Float poseX)
	{
		return new HypxrPassthroughCameras.Candidate(id, source, position, poseX);
	}

	@Test
	public void metaMetadataDecidesTheSidesOutright()
	{
		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(Arrays.asList(
			candidate("50", 0, 1, 0.032f),
			candidate("51", 0, 0, -0.032f)));
		assertEquals("51", selection.left.id);
		assertEquals("50", selection.right.id);
		assertTrue(selection.notes.toString(), selection.notes.isEmpty());
		assertTrue(selection.both());
	}

	@Test
	public void withoutPositionMetadataTheLensPosesOrderThem()
	{
		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(Arrays.asList(
			candidate("50", 0, null, 0.032f),
			candidate("51", 0, null, -0.032f)));
		assertEquals("51", selection.left.id);
		assertEquals("50", selection.right.id);
		// And it says so, because "smaller x is left" is an assumption about a
		// coordinate convention that nobody has verified on this device.
		assertEquals(1, selection.notes.size());
		assertTrue(selection.notes.get(0), selection.notes.get(0).contains("LENS_POSE_TRANSLATION"));
		assertTrue(selection.notes.get(0), selection.notes.get(0).contains("verify"));
	}

	@Test
	public void withNothingToGoOnItStillRecordsBothAndSaysSoLoudly()
	{
		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(Arrays.asList(
			candidate("51", null, null, null),
			candidate("50", null, null, null)));
		assertEquals("50", selection.left.id);
		assertEquals("51", selection.right.id);
		assertTrue(selection.notes.get(0), selection.notes.get(0).contains("may be swapped"));
	}

	@Test
	public void identicalLensPosesAreNotEvidenceOfASide()
	{
		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(Arrays.asList(
			candidate("50", 0, null, 0.0f),
			candidate("51", 0, null, 0.0f)));
		assertTrue(selection.notes.get(0), selection.notes.get(0).contains("may be swapped"));
	}

	@Test
	public void oneCameraIsBetterThanNone()
	{
		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(
			Collections.singletonList(candidate("50", 0, null, null)));
		assertEquals("50", selection.left.id);
		assertNull(selection.right);
		assertTrue(selection.any());
		assertFalse(selection.both());
		assertTrue(selection.notes.toString(), selection.notes.toString().contains("verify"));
	}

	@Test
	public void oneCameraThatKnowsItsSideKeepsIt()
	{
		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(
			Collections.singletonList(candidate("50", 0, 1, null)));
		assertNull(selection.left);
		assertEquals("50", selection.right.id);
	}

	@Test
	public void noCandidatesIsNotACrash()
	{
		HypxrPassthroughCameras.Selection empty = HypxrPassthroughCameras.select(new ArrayList<>());
		assertFalse(empty.any());
		assertNull(HypxrPassthroughCameras.select(null).left);
	}

	@Test
	public void theSizeChosenIsTheLargestThatFitsTheRequest()
	{
		// The sizes Meta's own sample observed on a pre-v83 Quest 3.
		List<int[]> offered = Arrays.asList(
			new int[]{320, 240}, new int[]{640, 480}, new int[]{800, 600}, new int[]{1280, 960});
		List<String> notes = new ArrayList<>();

		assertArrayEquals(new int[]{1280, 960}, HypxrPassthroughCameras.chooseSize(offered, 1280, 960, notes));
		assertTrue(notes.isEmpty());

		assertArrayEquals(new int[]{640, 480}, HypxrPassthroughCameras.chooseSize(offered, 700, 700, notes));
		assertTrue(notes.get(0), notes.get(0).contains("camera offered 640x480"));
	}

	@Test
	public void aRequestBelowEverythingOnOfferStillRecords()
	{
		List<int[]> offered = Arrays.asList(new int[]{1280, 960}, new int[]{1280, 1280});
		List<String> notes = new ArrayList<>();
		assertArrayEquals(new int[]{1280, 960}, HypxrPassthroughCameras.chooseSize(offered, 320, 240, notes));
		assertTrue(notes.get(0), notes.get(0).contains("below every size"));
	}

	@Test
	public void aCameraThatOffersNothingUsesTheRequestAndSaysSo()
	{
		List<String> notes = new ArrayList<>();
		assertArrayEquals(new int[]{1280, 960}, HypxrPassthroughCameras.chooseSize(new ArrayList<>(), 1280, 960, notes));
		assertTrue(notes.get(0), notes.get(0).contains("no sizes"));
	}

	@Test
	public void metaVendorKeysAreSpelledExactly()
	{
		assertEquals("com.meta.extra_metadata.camera_source", HypxrPassthroughCameras.KEY_CAMERA_SOURCE);
		assertEquals("com.meta.extra_metadata.position", HypxrPassthroughCameras.KEY_POSITION);
		assertEquals(0, HypxrPassthroughCameras.SOURCE_PASSTHROUGH);
		assertEquals(0, HypxrPassthroughCameras.POSITION_LEFT);
		assertEquals(1, HypxrPassthroughCameras.POSITION_RIGHT);
	}

	private static void assertArrayEquals(int[] expected, int[] actual)
	{
		org.junit.Assert.assertArrayEquals(expected, actual);
	}
}
