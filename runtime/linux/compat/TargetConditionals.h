/* Linux: nothing here is an Apple target. The runtime's Apple-only paths are guarded on
 * __APPLE__ or on TARGET_OS_IPHONE, which this stub answers false to. */
#pragma once
#define TARGET_OS_IPHONE 0
#define TARGET_OS_OSX 0
#define TARGET_OS_IOS 0