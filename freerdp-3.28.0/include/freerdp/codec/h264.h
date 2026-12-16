/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * H.264 Bitmap Compression
 *
 * Copyright 2014 Mike McDonald <Mike.McDonald@software.dell.com>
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

#ifndef FREERDP_CODEC_H264_H
#define FREERDP_CODEC_H264_H

#include <winpr/wlog.h>

#include <freerdp/api.h>
#include <freerdp/types.h>
#include <freerdp/channels/rdpgfx.h>

#ifdef __cplusplus
extern "C"
{
#endif

	typedef struct S_H264_CONTEXT_SUBSYSTEM H264_CONTEXT_SUBSYSTEM;
	typedef struct S_H264_CONTEXT H264_CONTEXT;
	typedef struct S_YUV_CONTEXT YUV_CONTEXT;

	/** @brief 一帧 dma_buf 交付内容在客户端应扮演的角色。 */
	typedef enum
	{
		H264_DMABUF_ROLE_NV12 = 0,    /**< 整帧 NV12（AVC420）：可直接当作一张 RGB 图渲染 */
		H264_DMABUF_ROLE_AVC444_LUMA, /**< AVC444 主流：整幅亮度 + 主流自带的半分辨率色度 */
		H264_DMABUF_ROLE_AVC444_CHROMA /**< AVC444 辅助流：按 16 行/象限打包的 4:4:4 色度 */
	} H264_DMABUF_ROLE;

	/**
	 * @brief 一帧通过 dma_buf 零拷贝交付的解码结果（NV12，两个平面同属一个 object）。
	 *
	 * 该结构只描述布局，不持有 fd 的所有权：回调实现必须在返回前决定是否
	 * dup()，回调返回后 FreeRDP 会立即 close() frame->fd。
	 *
	 * AVC444 的每一帧由两条子流组成，回调会被调用两次（分别带
	 * H264_DMABUF_ROLE_AVC444_LUMA / _CHROMA）：两条子流的解码输出都是整幅
	 * 累积画面，客户端只要各自保留最新一张做 GPU 合成即可，无需更新矩形。
	 */
	typedef struct
	{
		int fd;           /**< dma_buf 文件描述符 */
		UINT32 fourcc;    /**< DRM 格式，目前恒为 DRM_FORMAT_NV12 */
		UINT32 width;     /**< 图像宽度（像素） */
		UINT32 height;    /**< 图像高度（像素） */
		UINT64 modifier;  /**< DRM 格式 modifier，DRM_FORMAT_MOD_INVALID 表示未知 */
		UINT32 num_planes;
		UINT32 offset[2]; /**< 各平面在 object 内的字节偏移 */
		UINT32 pitch[2];  /**< 各平面行跨度（字节） */
		UINT32 role;      /**< H264_DMABUF_ROLE，见上 */
		/**
		 * @brief AVC444 对齐后的总宽度（yuv.c 里的 alignedWidth）。
		 *
		 * 辅助流的色度是按「总宽向上取整到 32」分区打包的，客户端重排时
		 * 必须用同一个值，不能用 frame 宽度。
		 */
		UINT32 alignedWidth;
	} H264_DMABUF_FRAME;

	/** @brief 零拷贝帧回调。返回 TRUE 表示调用方已接管该帧，FreeRDP 不再做 CPU 回读。 */
	typedef BOOL (*pfnH264DmaBufCallback)(const H264_DMABUF_FRAME* frame, void* userdata);

	/**
	 * @brief 注册零拷贝帧接收回调（进程内全局，同一时刻只支持一个消费者）。
	 * @since version 3.28.0
	 */
	FREERDP_API void h264_dmabuf_set_callback(pfnH264DmaBufCallback callback, void* userdata);

	/**
	 * @brief 启用/关闭零拷贝交付。默认关闭，调用方需先确认自身具备
	 *        EGL dma_buf 导入能力后再打开，否则会白丢帧。
	 * @since version 3.28.0
	 */
	FREERDP_API void h264_dmabuf_set_enabled(BOOL enable);

	/** @brief 查询零拷贝交付是否处于启用状态。 */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL h264_dmabuf_is_enabled(void);

	/**
	 * @brief 取出并清除「上一帧 AVC420 更新已通过 dma_buf 交付」标记。
	 *
	 * 由 GDI 输出层在把 surface 内容缩放/拷贝到主缓冲前查询：为 TRUE 时
	 * surface 数据并未被写入，必须跳过 CPU 缩放。
	 * @since version 3.28.0
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL h264_dmabuf_take_frame_delivered(H264_CONTEXT* h264);

	typedef enum
	{
		H264_RATECONTROL_VBR = 0,
		H264_RATECONTROL_CQP
	} H264_RATECONTROL_MODE;

	/**
	 * @brief The usage types for H264 encoding
	 * @since version 3.6.0
	 */
	typedef enum
	{
		H264_SCREEN_CONTENT_REAL_TIME = 0,
		H264_SCREEN_CONTENT_NON_REAL_TIME,
		H264_CAMERA_VIDEO_REAL_TIME,
		H264_CAMERA_VIDEO_NON_REAL_TIME,

	} H264_USAGETYPE;

	typedef enum
	{
		H264_CONTEXT_OPTION_RATECONTROL,
		H264_CONTEXT_OPTION_BITRATE,
		H264_CONTEXT_OPTION_FRAMERATE,
		H264_CONTEXT_OPTION_QP,
		H264_CONTEXT_OPTION_USAGETYPE, /** @since version 3.6.0 */
		H264_CONTEXT_OPTION_HW_ACCEL,  /** set to request hw accel, get to check if hw accel is on,
		                                  @since version 3.11.0 */
	} H264_CONTEXT_OPTION;

	FREERDP_API void free_h264_metablock(RDPGFX_H264_METABLOCK* meta);

	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL h264_context_set_option(H264_CONTEXT* h264, H264_CONTEXT_OPTION option,
	                                         UINT32 value);

	WINPR_ATTR_NODISCARD
	FREERDP_API UINT32 h264_context_get_option(H264_CONTEXT* h264, H264_CONTEXT_OPTION option);

	WINPR_ATTR_NODISCARD
	FREERDP_API INT32 avc420_compress(H264_CONTEXT* h264, const BYTE* pSrcData, DWORD SrcFormat,
	                                  UINT32 nSrcStep, UINT32 nSrcWidth, UINT32 nSrcHeight,
	                                  const RECTANGLE_16* regionRect, BYTE** ppDstData,
	                                  UINT32* pDstSize, RDPGFX_H264_METABLOCK* meta);

	/** @brief API for user to fill YUV I420 buffer before encoding
	 *
	 *  @param h264 The h264 context to query
	 *  @param nSrcStride The size of a line in bytes of the source image
	 *  @param nSrcWidth The width of the source image in pixels
	 *  @param nSrcHeight The height of the source image
	 *  @param YUVData A pointer to hold the current YUV buffers
	 *  @param stride A pointer to hold the byte length of a line in the YUV buffers
	 *  @return \b >= 0 for success, \b <0 for an error
	 *  @since version 3.6.0
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API INT32 h264_get_yuv_buffer(H264_CONTEXT* h264, UINT32 nSrcStride, UINT32 nSrcWidth,
	                                      UINT32 nSrcHeight, BYTE* YUVData[3], UINT32 stride[3]);

	/**
	 * @brief Compress currently filled image data to H264 stream
	 *
	 * @param h264 The H264 context to use for compression
	 * @param ppDstData A pointer that will hold the allocated result buffer
	 * @param pDstSize A pointer for the destination buffer size in bytes
	 * @return \b >= 0 for success, \b <0 for an error
	 * @since version 3.6.0
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API INT32 h264_compress(H264_CONTEXT* h264, BYTE** ppDstData, UINT32* pDstSize);

	WINPR_ATTR_NODISCARD
	FREERDP_API INT32 avc420_decompress(H264_CONTEXT* h264, const BYTE* pSrcData, UINT32 SrcSize,
	                                    BYTE* pDstData, DWORD DstFormat, UINT32 nDstStep,
	                                    UINT32 nDstWidth, UINT32 nDstHeight,
	                                    const RECTANGLE_16* regionRects, UINT32 numRegionRect);

	WINPR_ATTR_NODISCARD
	FREERDP_API INT32 avc444_compress(H264_CONTEXT* h264, const BYTE* pSrcData, DWORD SrcFormat,
	                                  UINT32 nSrcStep, UINT32 nSrcWidth, UINT32 nSrcHeight,
	                                  BYTE version, const RECTANGLE_16* regionRect, BYTE* op,
	                                  BYTE** pDstData, UINT32* pDstSize, BYTE** pAuxDstData,
	                                  UINT32* pAuxDstSize, RDPGFX_H264_METABLOCK* meta,
	                                  RDPGFX_H264_METABLOCK* auxMeta);

	WINPR_ATTR_NODISCARD
	FREERDP_API INT32 avc444_decompress(H264_CONTEXT* h264, BYTE op,
	                                    const RECTANGLE_16* regionRects, UINT32 numRegionRect,
	                                    const BYTE* pSrcData, UINT32 SrcSize,
	                                    const RECTANGLE_16* auxRegionRects, UINT32 numAuxRegionRect,
	                                    const BYTE* pAuxSrcData, UINT32 AuxSrcSize, BYTE* pDstData,
	                                    DWORD DstFormat, UINT32 nDstStep, UINT32 nDstWidth,
	                                    UINT32 nDstHeight, UINT32 codecId);

	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL h264_context_reset(H264_CONTEXT* h264, UINT32 width, UINT32 height);

	FREERDP_API void h264_context_free(H264_CONTEXT* h264);

	WINPR_ATTR_MALLOC(h264_context_free, 1)
	WINPR_ATTR_NODISCARD
	FREERDP_API H264_CONTEXT* h264_context_new(BOOL Compressor);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_CODEC_H264_H */
