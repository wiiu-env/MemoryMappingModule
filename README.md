## Usage
(`[ENVIRONMENT]` is a placeholder for the actual environment name.)

1. Copy the file `MemoryMappingModule.wms` into `sd:/wiiu/environments/[ENVIRONMENT]/modules`.  
2. Requires the [WUMSLoader](https://github.com/wiiu-env/WUMSLoader) in `sd:/wiiu/environments/[ENVIRONMENT]/modules/setup`.

## Memory regions

The module maps physical memory that belongs to other processes, but is free in their heaps. Before a region is used, it is
claimed: the module edits the bookkeeping of the heap that owns it, so the owner never uses this memory itself. A region that
can't be claimed is not used. If the BAT region can't be claimed, the module stops with an error.

| Region | Physical address | Size | Owner |
|--------|------------------|------|-------|
| BAT (0x00800000) | 0x30800000-0x31000000 | 8192 KiB | root.rpx, default heap |
| Heap 1 | 0x2E8C0000-0x2FF80000 | 23296 KiB | HOME Menu, code heap of the loader |
| Heap 2 | 0x31000000-0x31E20000 | 14464 KiB | root.rpx, default heap |
| Heap 3 | 0x2D8E0000-0x2DFA0000 | 6912 KiB | HOME Menu, default heap |
| Heap 4 | 0x2D3C0000-0x2D880000 | 4864 KiB | HOME Menu, sead heap "Remain" |
| Heap 5 | 0x33A60000-0x33E60000 | 4096 KiB | error process, default heap |
| Video | 0x1A020000-0x1AE80000 | 14720 KiB | loader, shared read heap |

The regions are defined in `source/memory_mapping.h`, the claiming is explained in `source/claim_memory/heap_claims.cpp`.

The GPU can normally only reach the video region and the memory of the foreground process. The module patches the PPC kernel
so that the GPU can access all regions. `MEMAllocFromMappedMemoryForGX2Ex` uses the video region
first and the heaps once it is full. If the patch can't be applied, it only uses the video region.

Claims are never undone: after changing the bounds of a region, reboot the console.

## Buildflags

### Logging
Building via `make` only logs errors (via OSReport). To enable logging via the [LoggingModule](https://github.com/wiiu-env/LoggingModule) set `DEBUG` to `1` or `VERBOSE`.

`make` Logs errors only (via OSReport).  
`make DEBUG=1` Enables information and error logging via [LoggingModule](https://github.com/wiiu-env/LoggingModule).  
`make DEBUG=VERBOSE` Enables verbose information and error logging via [LoggingModule](https://github.com/wiiu-env/LoggingModule).  

## Building using the Dockerfile

It's possible to use a docker image for building. This way you don't need anything installed on your host system.

```
# Build docker image (only needed once)
docker build . -t memorymappingmodule-builder

# make 
docker run -it --rm -v ${PWD}:/project memorymappingmodule-builder make

# make clean
docker run -it --rm -v ${PWD}:/project memorymappingmodule-builder make clean
```

## Format the code via docker
`docker run --rm -it  -v ${PWD}:/src ghcr.io/wiiu-env/clang-format:13.0.0-2 -r ./source  -i`

# AI disclosure
Parts of this code were written and reviewed with the help of AI tools. Every line has been reviewed by a human, and all changes have been tested by a human.