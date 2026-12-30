#pragma once
// From here on the calls that decide which way a frame goes to the headset lead through HeadsetPath.hpp.
#include "HeadsetPath.hpp"

#define xrCreateSwapchain uevr::headset_path::create_swapchain
#define xrDestroySwapchain uevr::headset_path::destroy_swapchain
#define xrEnumerateSwapchainImages uevr::headset_path::swapchain_images
#define xrAcquireSwapchainImage uevr::headset_path::acquire_image
#define xrWaitSwapchainImage uevr::headset_path::wait_image
#define xrReleaseSwapchainImage uevr::headset_path::release_image
#define xrWaitFrame uevr::headset_path::wait_frame
#define xrBeginFrame uevr::headset_path::begin_frame
#define xrEndFrame uevr::headset_path::end_frame
