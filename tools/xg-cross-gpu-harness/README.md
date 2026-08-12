# Cross-GPU swapchain harness (test only)

Exercises the carried Monado patches `patches/monado/0009..0014`, and the
server-side cross-GPU helpers, by calling that code itself — `vk_ic_allocate`,
`vk_ic_get_handles`, `vk_create_image_from_native`,
`vk_create_and_submit_fence_native`, `vk_create_fence_sync_from_native`,
`vk_check_dma_buf_import_support`, and `server/utils/cross_gpu.cpp` compiled
straight in — rather than by re-implementing the call sequences beside them.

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
xg_harness                     # everything: the checks below, then the swapchain tests
xg_harness --same-device       # both roles on one GPU, flag off: the legacy path
xg_harness --array-size 2      # multiview swapchain
xg_harness --client-local-depth # D32S8 client-local split swapchain allocations
xg_harness --probe-opaque-fd-semaphore
```

Three of the checks allocate nothing and only ask the two devices questions.
They run first by default, because a disagreement about what is shareable is
what explains a later failure. Naming any of them runs only those:

```
xg_harness --client-gpu        # every spelling the "client-gpu" config key takes
xg_harness --formats           # the advertised format list, with and without cross-GPU
xg_harness --import-gate       # the array-size refusal the client makes before allocating
```

`--probe-opaque-fd-semaphore` deliberately attempts the cross-vendor OPAQUE_FD
timeline semaphore import that patch 0011 exists to avoid. **Run it in its own
process and last**: a failed import of that kind has been measured to leave the
NVIDIA device unable to allocate images in device-local memory for the rest of
that `VkDevice`'s life, so anything measured after it in the same process is
suspect.
