/** \file fitsImageDimensions.hpp
 * \brief FITS dimension validation and cube index arithmetic.
 */

#ifndef rtimv_fitsImageDimensions_hpp
#define rtimv_fitsImageDimensions_hpp

#include <fitsio.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace rtimv
{

/// Checked CFITSIO coordinates and the number of float pixels in the requested image.
struct fitsImageDimensions
{
    std::array<long, 3> m_lastPixel{ 1, 1, 1 }; ///< Inclusive, one-based upper coordinates for the subset read.

    size_t m_pixelCount{ 0 }; ///< Pixel count, or zero if the dimensions cannot be used.
};

/// Read and validate a two-dimensional image or a three-dimensional cube.
fitsImageDimensions readFitsImageDimensions( fitsfile *file,  /**< [in] Open image HDU. */
                                             int axisCount,   /**< [in] Number of axes in the HDU. */
                                             bool firstPlane, /**< [in] Read only the first plane of a cube. */
                                             int &status      /**< [in,out] CFITSIO status. */
);

/// Wrap a signed plane step within a nonempty cube.
uint32_t fitsPlaneAfterStep( uint32_t plane,      /**< [in] Starting plane index. */
                             uint32_t planeCount, /**< [in] Number of planes, or zero if not loaded. */
                             int32_t step         /**< [in] Signed plane offset. */
);

} // namespace rtimv

#endif // rtimv_fitsImageDimensions_hpp
