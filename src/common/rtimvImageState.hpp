/** \file rtimvImageState.hpp
 * \brief Source and cube metadata for the displayed image.
 */

#ifndef rtimv_rtimvImageState_hpp
#define rtimv_rtimvImageState_hpp

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rtimv
{

/// Identify the configured source for one image slot.
struct imageSource
{
    /// Configured key as supplied to the viewer or server. Empty for an unused slot.
    std::string m_key;

    /// Absolute FITS file path on the source host, when available.
    std::string m_fitsPath;
};

/// Describe the main image's displayed plane and cube playback.
struct cubeState
{
    /// Number of planes. Zero before the first displayed image and one for a 2D image.
    std::uint32_t m_planeCount{ 0 };

    /// Zero-based index of the displayed plane when there is an image.
    std::uint32_t m_plane{ 0 };

    /// Playback direction. A negative value steps backward.
    int m_direction{ 1 };

    /// Scheduled playback rate, including the speed multiplier. Zero when paused or outside cube mode.
    float m_playbackFPS{ 0 };
};

/// Read-only snapshot of the viewer's source and cube metadata.
struct imageState
{
    /// Indices of the supported image sources.
    enum slot : std::size_t
    {
        main,       ///< Source displayed in the viewer.
        dark,       ///< Dark subtraction source.
        mask,       ///< Ordinary image mask.
        satMask,    ///< Saturation mask.
        sourceCount ///< Number of supported source slots.
    };

    /// Main image and auxiliary sources in slot order.
    std::array<imageSource, sourceCount> m_sources;

    /// Displayed plane and playback settings for the main source.
    cubeState m_cube;
};

} // namespace rtimv

#endif // rtimv_rtimvImageState_hpp
