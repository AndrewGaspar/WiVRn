package org.meumeu.wivrn;

import static org.junit.Assert.assertEquals;

import java.util.Arrays;
import org.junit.Test;

public class HypxrJsonTest
{
	@Test
	public void stringsAreEscapedIncludingControlCharacters()
	{
		assertEquals("null", HypxrJson.string(null));
		assertEquals("\"\"", HypxrJson.string(""));
		assertEquals("\"a\\\"b\"", HypxrJson.string("a\"b"));
		assertEquals("\"a\\\\b\"", HypxrJson.string("a\\b"));
		assertEquals("\"a\\nb\"", HypxrJson.string("a\nb"));
		assertEquals("\"a\\tb\"", HypxrJson.string("a\tb"));
		// A camera note is built from exception text and could carry anything
		assertEquals("\"\\u0000\"", HypxrJson.string("\u0000"));
	}

	@Test
	public void numbersAreWrittenWithoutTrailingNoise()
	{
		assertEquals("0", HypxrJson.number(0.0f));
		// An axis flip turns a zero component into a negative zero, which is
		// legal JSON and reads as a mistake.
		assertEquals("0", HypxrJson.number(-0.0f));
		assertEquals("1", HypxrJson.number(1.0f));
		assertEquals("613.5", HypxrJson.number(613.5f));
		assertEquals("-0.5", HypxrJson.number(-0.5f));
	}

	@Test
	public void aValueThatIsNotANumberIsNotWrittenAsOne()
	{
		// A calibration entry the camera did not fill in must not turn the whole
		// record into something no JSON parser accepts.
		assertEquals("null", HypxrJson.number(Float.NaN));
		assertEquals("null", HypxrJson.number(Float.POSITIVE_INFINITY));
		assertEquals("null", HypxrJson.number(Float.NEGATIVE_INFINITY));
	}

	@Test
	public void arraysDistinguishEmptyFromAbsent()
	{
		assertEquals("null", HypxrJson.floats(null));
		assertEquals("[]", HypxrJson.floats(new float[]{}));
		assertEquals("[1,2.5]", HypxrJson.floats(new float[]{1.0f, 2.5f}));
		assertEquals("null", HypxrJson.ints(null));
		assertEquals("[0,0,1280,960]", HypxrJson.ints(new int[]{0, 0, 1280, 960}));
		assertEquals("null", HypxrJson.strings(null));
		assertEquals("[]", HypxrJson.strings(Arrays.asList()));
		assertEquals("[\"a\",\"b\"]", HypxrJson.strings(Arrays.asList("a", "b")));
	}
}
