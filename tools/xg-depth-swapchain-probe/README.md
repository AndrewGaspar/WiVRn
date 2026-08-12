# OpenXR D32S8 swapchain probe

This developer probe validates WiVRn's cross-device D32S8 path independently
of a game. It creates a Vulkan OpenXR session on the runtime-selected client
GPU, requires `VK_FORMAT_D32_SFLOAT_S8_UINT` in the format list, then creates,
enumerates, acquires, waits for, renders into, and releases color and D32S8
swapchains. Finally it submits one stereo
`XR_KHR_composition_layer_depth` projection frame.

The depth usage is the tuple requested by OVRPlugin:
`DEPTH_STENCIL_ATTACHMENT | SAMPLED`.

```sh
cmake -S tools/xg-depth-swapchain-probe -B /tmp/xg-depth-probe
cmake --build /tmp/xg-depth-probe -j8
XR_RUNTIME_JSON=/home/ajg/code/wivrn-xg/build-server/openxr_wivrn-dev.json \
  /tmp/xg-depth-probe/xg_depth_swapchain_probe
```

Exit code 77 means the runtime was reachable but the headset did not make the
session ready within ten seconds. Other nonzero exits print the failing
OpenXR/Vulkan call.
