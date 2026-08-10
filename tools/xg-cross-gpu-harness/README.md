# Cross-GPU swapchain harness (test only)

Exercises the three carried Monado patches `patches/monado/0009..0011` by
calling the patched code itself — `vk_ic_allocate`, `vk_ic_get_handles`,
`vk_create_image_from_native`, `vk_create_and_submit_fence_native`,
`vk_create_fence_sync_from_native` — rather than by re-implementing the call
sequences beside them.

It stands in for the two processes those patches sit between: a *server* device
that allocates swapchain images the way `comp_swapchain_create_init` does, and a
*client* device that imports them the way `client_vk_swapchain_create` does. The
client writes a deterministic pattern into each imported image, hands ownership
over through `VK_QUEUE_FAMILY_FOREIGN_EXT`, and the server reads every pixel
back and compares — the real direction, since the game renders into the image
and the compositor samples it.

This is **not** part of the WiVRn build. It is a developer check for the patch
series, and it takes no DRM master, opens no compositor and touches no running
session.

## Build

```
cmake -S tools/xg-cross-gpu-harness -B <build> \
    -DMONADO_SRC=<wivrn build dir>/_deps/monado-src \
    -DMONADO_BUILD=<wivrn build dir>/_deps/monado-build
cmake --build <build> -j8
```

`<wivrn build dir>` is any WiVRn server build directory, since the patches are
applied to the Monado it fetches.

## Run

```
xg_harness                     # cross-device: server = AMD, client = NVIDIA
xg_harness --same-device       # both roles on one GPU, flag off: the legacy path
xg_harness --array-size 2      # multiview swapchain
xg_harness --probe-opaque-fd-semaphore
```

`--probe-opaque-fd-semaphore` deliberately attempts the cross-vendor OPAQUE_FD
timeline semaphore import that patch 0011 exists to avoid. **Run it in its own
process and last**: a failed import of that kind has been measured to leave the
NVIDIA device unable to allocate images in device-local memory for the rest of
that `VkDevice`'s life, so anything measured after it in the same process is
suspect.
