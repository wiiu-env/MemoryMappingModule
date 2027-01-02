#pragma once

// Returns false if the kernel is not supported or the change failed; then the GPU only reaches the video region.
bool EnableGPUAccessToAllRegions();
