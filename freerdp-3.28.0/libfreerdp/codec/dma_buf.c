/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * H.264 dma_buf zero copy frame delivery
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <freerdp/config.h>

#include <winpr/wlog.h>
#include <winpr/assert.h>

#include <freerdp/log.h>
#include <freerdp/codec/h264.h>

#include "h264.h"

#if defined(WITH_VAAPI) && !defined(_WIN32)
#include <unistd.h>

#include <va/va.h>
#include <va/va_drmcommon.h>
#include <libdrm/drm_fourcc.h>
#define FREERDP_HAVE_DMABUF_EXPORT 1
#endif

#define TAG FREERDP_TAG("codec.dmabuf")

/* 回调与开关都是进程级的：客户端在建立连接前注册回调，在渲染线程探测到
 * EGL dma_buf 导入能力后打开开关。二者都只写一次，读侧不做加锁。 */
static pfnH264DmaBufCallback g_callback = nullptr;
static void* g_callbackUserdata = nullptr;
static volatile BOOL g_enabled = FALSE;

void h264_dmabuf_set_callback(pfnH264DmaBufCallback callback, void* userdata)
{
	g_callback = callback;
	g_callbackUserdata = userdata;
}

void h264_dmabuf_set_enabled(BOOL enable)
{
	g_enabled = enable;
}

BOOL h264_dmabuf_is_enabled(void)
{
	return g_enabled && (g_callback != nullptr);
}

BOOL h264_dmabuf_take_frame_delivered(H264_CONTEXT* h264)
{
	if (!h264)
		return FALSE;

	const BOOL delivered = h264->dmaBufFrameDelivered;
	h264->dmaBufFrameDelivered = FALSE;
	return delivered;
}

FREERDP_LOCAL BOOL h264_dmabuf_export_surface(H264_CONTEXT* h264, void* vaDisplay,
                                              UINT32 vaSurfaceID)
{
#ifdef FREERDP_HAVE_DMABUF_EXPORT
	/* 失败原因只提示一次，避免逐帧刷日志 */
	static BOOL warned = FALSE;

	if (!h264 || !h264_dmabuf_is_enabled() || !vaDisplay)
		return FALSE;

	VADRMPRIMESurfaceDescriptor desc = { 0 };
	const VAStatus st = vaExportSurfaceHandle(
	    (VADisplay)vaDisplay, (VASurfaceID)vaSurfaceID, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
	    VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc);
	if (st != VA_STATUS_SUCCESS)
	{
		if (!warned)
		{
			warned = TRUE;
			WLog_Print(WLog_Get(TAG), WLOG_WARN, "vaExportSurfaceHandle failed: %s",
			           vaErrorStr(st));
		}
		return FALSE;
	}

	/* 客户端按「NV12 单图 + GL_TEXTURE_EXTERNAL_OES」导入，要求两个平面同属一个 object */
	BOOL ok = (desc.num_objects == 1) && (desc.num_layers >= 2) && (desc.layers[0].num_planes > 0) &&
	          (desc.layers[1].num_planes > 0);

	BOOL taken = FALSE;
	if (ok)
	{
		H264_DMABUF_FRAME frame = { 0 };
		frame.fd = desc.objects[0].fd;
		frame.fourcc = DRM_FORMAT_NV12;
		frame.width = desc.width;
		frame.height = desc.height;
		frame.modifier = desc.objects[0].drm_format_modifier;
		frame.num_planes = 2;
		frame.offset[0] = desc.layers[0].offset[0];
		frame.pitch[0] = desc.layers[0].pitch[0];
		frame.offset[1] = desc.layers[1].offset[0];
		frame.pitch[1] = desc.layers[1].pitch[0];
		frame.role = h264->dmaBufRole;
		frame.alignedWidth = h264->dmaBufAlignedWidth;
		taken = g_callback(&frame, g_callbackUserdata);
	}

	for (UINT32 i = 0; i < desc.num_objects; i++)
	{
		if (desc.objects[i].fd >= 0)
			(void)close(desc.objects[i].fd);
	}
	return taken;
#else
	(void)h264;
	(void)vaDisplay;
	(void)vaSurfaceID;
	return FALSE;
#endif
}
