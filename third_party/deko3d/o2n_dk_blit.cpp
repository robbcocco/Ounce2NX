// Ounce2NX: deko3d 0.5.0's 2D engine blits with a block-linear image's true
// width. ImageInfo::fromImageView rounds that width up to the image's tile
// (16 texels for RGBA8), and Blit2DEngine hands it to the engine as the
// surface width, where the bilinear filter clamps: a filtered scaled blit
// from an image whose width is not a multiple of its tile mixed the padding
// past its right edge into the last column. The width rounds to the same
// tiles in the engine, so the layout does not change. Linked with
// -Wl,--wrap on the function's symbol (app/Makefile); dk_image.o calls it.
#include "dk_image.h"

using namespace dk::detail;

#define O2N_BLIT2D _ZN2dk6detail12Blit2DEngineEPNS0_6CmdBufERKNS0_9ImageInfoES5_RKNS0_10BlitParamsEiijj
#define O2N_CAT(a, b) a##b
#define O2N_NAME(a, b) O2N_CAT(a, b)

extern "C" void O2N_NAME(__real_, O2N_BLIT2D)(DkCmdBuf obj, ImageInfo const& src,
                                               ImageInfo const& dst, BlitParams const& params,
                                               int32_t dudx, int32_t dvdy, uint32_t flags,
                                               uint32_t factor);

extern "C" void O2N_NAME(__wrap_, O2N_BLIT2D)(DkCmdBuf obj, ImageInfo const& src,
                                               ImageInfo const& dst, BlitParams const& params,
                                               int32_t dudx, int32_t dvdy, uint32_t flags,
                                               uint32_t factor)
{
	ImageInfo s = src, d = dst;
	if (!s.m_isLinear)
		s.m_horizontal = s.m_widthMs;
	if (!d.m_isLinear)
		d.m_horizontal = d.m_widthMs;
	O2N_NAME(__real_, O2N_BLIT2D)(obj, s, d, params, dudx, dvdy, flags, factor);
}
