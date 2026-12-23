// Says if this build runs at full speed. The tests with much data do less in the other builds.
#pragma once

#if defined(__has_feature)
#define VW_HAS_FEATURE(name) __has_feature(name)
#else
#define VW_HAS_FEATURE(name) 0
#endif

namespace vw::test {

// The memory checker makes the engine about 40 times slower. The race detector is optimized too, but slow.
#if defined(NDEBUG) && !defined(__SANITIZE_THREAD__) && !VW_HAS_FEATURE(thread_sanitizer)
inline constexpr bool kFastBuild = true;
#else
inline constexpr bool kFastBuild = false;
#endif

}  // namespace vw::test
