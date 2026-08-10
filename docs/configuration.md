# Configurable items

Configuration is done on server side.
Files are read from
- `/usr/share/wivrn/config.json` (where `/usr` is selected at configure time with `CMAKE_INSTALL_PREFIX`)
- `/etc/wivrn/config.json`
- `$XDG_CONFIG_HOME/wivrn/config.json` or if `$XDG_CONFIG_HOME` is not set, `$HOME/.config/wivrn/config.json`.

Files later in the list replace top-level values from previous ones.

If you installed WiVRn from a flatpack, the config is in `$HOME/.var/app/io.github.wivrn.wivrn/config/wivrn/config.json`.

All elements are optional and have default values.

## `client-gpu`
Default value: unset, meaning the GPU the compositor itself uses.

The GPU that OpenXR applications are told to render on, when it should not be the one the server
composites and encodes on. On a laptop with both an integrated and a discrete GPU this is what lets
a game run on the discrete GPU while the compositor stays on the integrated one.

Accepted forms, all naming the same thing:

- a DRM render or primary node path, `"/dev/dri/renderD128"` or `"/dev/dri/card1"`;
- the bare node name, `"renderD128"` or `"card1"`;
- the Vulkan device UUID as 32 hexadecimal digits, `"0fec34e97f02f760a848bc113180d8ec"`. Case is
  ignored and `-`, `:` and spaces may be used as separators, so what `vulkaninfo` prints can be
  pasted directly. Use this form if two drivers expose the same physical GPU, since a node path can
  then be ambiguous and is refused as such.

`null` is the same as leaving it out.

The named GPU must be visible to the server's own Vulkan instance, so an ICD filter such as
`VK_DRIVER_FILES` or `VK_ICD_FILENAMES` that hides it will make the server refuse to start, with the
devices it *could* see listed in the message.

Setting this has costs, and they are worth knowing before you do:

- Swapchain images have to be allocated in a layout both GPUs can read, which is slower to write into
  than the layout a single GPU would have chosen.
- Only the formats both GPUs can share are advertised, which is fewer than one GPU alone supports.
  Depth formats in particular are generally not shareable, so composition layers with depth become
  unavailable.
- Multiview swapchains may be impossible, depending on the drivers; an application that asks for one
  is refused with an error saying so rather than failing later.

### Example
```json
{
  "client-gpu": "/dev/dri/renderD128",
  "encoder": {"encoder": "vaapi", "device": "/dev/dri/renderD129"}
}
```

## `bit-depth`
Default value: `8` (bits)

Bit depth of the video. 8-bit is supported by all encoders. 10-bit is supported by `vaapi` and `nvenc` encoders using `h265` or `av1`.

## `encoder`
The encoder to use, either a single string or object applied to all streams, or a list of string or objects with values for left, right and alpha.
When a string it is used, it is equivalent to the `encoder` item of the object.

WiVRn encodes each eye separately, and the alpha channel as one for both eyes. Each stream is processed independently, this may use resources more effectively and reduce latency.

### `encoder`
Default value: `nvenc` if Nvidia GPU and compiled with nvenc, `vaapi` for all other GPU when compiled with ffmpeg, else `x264`.

Identifier of the encoder, one of
* `x264`: software encoding
* `nvenc`: Nvidia hardware encoding
* `vaapi`: AMD/Intel hardware encoding
* `vulkan`: experimental, for any GPU that supports vulkan video encode

### `codec`
Default value: best supported by both headset and encoder of `av1`, `h264`, `h265`.

One of `h264`, `h265`, `av1`, `raw`.

Not all encoders support every codec:
- `x264` encoder only supports `h264` codec
- `vulkan` encoder supports `h264` and `h265` codecs
- `raw` encoder only supports `raw` codec
- `nvenc` and `vaapi` support all codecs, except `raw`

If `nvenc` encoder is in use, you can refer to [nvidia website](https://developer.nvidia.com/video-encode-decode-support-matrix) to make sure that your GPU supports encoding with the desired codec.

### Examples
1. Simple configuration
```json
{
	"encoder": {
		"encoder": "vaapi",
		"codec": "h265"
	}
}
```
Use vaapi hardware encoding, h265 video codec (HEVC).

2. Hardware + software encoder
```json
{
	"encoder": [
		{
			"encoder": "vaapi",
			"codec": "h265",
		},
		{
			"encoder": "x264",
			"codec": "h264",
		},
		{
			"encoder": "vaapi",
			"codec": "h265",
		},
	]
}
```
Creates a hardware encoder for left eye and transparency, and a software encoder for right eye.

### `device`, only for vaapi
Default value: unset

Manually specify the device for encoding, can be used to offload encode to an iGPU. Device shall be in the form "/dev/dri/renderD128".


### `options` (very advanced)
Default value: unset

Json object of additional encoder-specific options, the recognized keys depend on the encoder.

For `vaapi`, `min-qp` is recognized and every other key is passed directly to ffmpeg `avcodec_open2`'s `option` parameter.

For `nvenc`, the only recognized key is `min-qp`.

#### `min-qp`, for nvenc and vaapi
Default value: `"18"`

Lower bound on the quantization parameter, as a string holding an integer in `[0, 51]`, `"0"` disables the bound.

Rate control targets a bitrate, so without a lower bound on the quantization parameter the encoder has no reason to ever stop lowering it: content that is already visually lossless still costs the full bitrate. Setting a bound lets the encoder undershoot the target once the picture is good enough, and leaves the rate control mode, the VBV and therefore latency untouched. Raise it to save more bandwidth on static content, lower it if fine detail (small text) looks soft.

```json
{
	"encoder": {
		"encoder": "nvenc",
		"codec": "h265",
		"options": { "min-qp": "18" }
	}
}
```

On `vaapi` it is applied as ffmpeg's `qmin`, which becomes `VAEncMiscParameterRateControl::min_qp`. It has no effect with `"codec": "h264"`: that path asks for constant bitrate rate control, in which the driver pads every undershoot back up to the target with filler data, and ffmpeg offers no way to disable that. `h265` and `av1` leave the mode to ffmpeg, which picks variable bitrate, where the bound works. Setting `qmin` directly in `options` still takes precedence over `min-qp`.

## `application`
Default value: unset

An application to start when connection with the headset is established, can be a string or an array of strings if parameters need to be provided.

### Example
```json
{
	"application": ["steam", "steam://launch/275850/VR"]
}
```
Launch No Man's Sky in VR mode on Steam when connection with headset is established.

## `tcp-only`
Default value: `false`

Only use TCP for communications with the client, this may have increased latency.
If `false` or unset, WiVRn will use both TCP and UDP.

### Example
```json
{
	"tcp-only": true
}
```

## `publish-service`
Default value: `avahi`

How to publish the service over the network, `avahi` or null.

If set to null, service will not be published and address has to be entered manually on the headset.

## `inhibit`
Default value: `session`

What a connected headset prevents the computer from doing, through the `Inhibit` method of
`org.freedesktop.login1`.

| Value | Suspend | Idle (screen dimming, screen saver, screen lock…) |
| --- | --- | --- |
| `session` | blocked while a headset is connected | blocked while a headset is connected |
| `worn` | blocked while a headset is connected | blocked only while the headset is worn |
| `sleep-only` | blocked while a headset is connected | never blocked |
| `none` or null | never blocked | never blocked |

With `worn`, taking the headset off releases the idle inhibitor and the desktop idle timers
restart from zero, so the usual delay before the screen saver or the screen lock applies;
putting the headset back on before they expire cancels them.

The headset counts as worn while it reports user presence (`XR_EXT_user_presence`, when it
supports it and actually sends the events) *and* its session is visible. The session stops
being visible when the headset is taken off, but also when the client is put in the
background, so switching to another application on the headset also releases the idle
inhibitor. Until the headset has reported either, it is considered worn, so `worn` is never
worse than `session`.

### Example
```json
{
	"inhibit": "worn"
}
```

## `openvr-compat-path`
Default value: unset

Provides the path to the directory of an OpenVR compatibility tool (such as OpenComposite).

If unset, WiVRn will autodetect the path of such a tool as usual (see [the SteamVR guide](./steamvr.md)).

If set to an null, WiVRn will not manage the OpenVR configuration.

## `hid-forwarding`
Default value: `false`

Only available when the `uinput` kernel module is loaded and the user has write access.

Enables the forwarding of keyboard and mouse input from the client to the server.

## `debug-gui`
Default value: `false`

Only available when built with `WIVRN_FEATURE_DEBUG_GUI`.

Enables the Monado debug gui.

## `use-steamvr-lh`
Default value: `false`

Only available when built with `WIVRN_FEATURE_STEAMVR_LIGHTHOUSE`

Enables the driver to load SteamVR Lighthouse devices.

## `port`
Default value: `9757`

Change the TCP/UDP port used for the connection.

## `hostname`
Default value: unset

If set, overrides the name displayed in the server list.
