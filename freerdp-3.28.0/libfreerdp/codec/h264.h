/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RemoteFX Codec Library - Decode
 *
 * Copyright 2018 Armin Novak <anovak@thincast.com>
 * Copyright 2018 Thincast Technologies GmbH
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

#ifndef FREERDP_LIB_CODEC_H264_H
#define FREERDP_LIB_CODEC_H264_H

#include <freerdp/api.h>
#include <freerdp/config.h>
#include <freerdp/codec/h264.h>

#ifdef __cplusplus
extern "C"
{
#endif

	typedef BOOL (*pfnH264SubsystemInit)(H264_CONTEXT* h264);
	typedef void (*pfnH264SubsystemUninit)(H264_CONTEXT* h264);

	typedef int (*pfnH264SubsystemDecompress)(H264_CONTEXT* WINPR_RESTRICT h264,
	                                          const BYTE* WINPR_RESTRICT pSrcData, UINT32 SrcSize);
	typedef int (*pfnH264SubsystemCompress)(H264_CONTEXT* WINPR_RESTRICT h264,
	                                        const BYTE** WINPR_RESTRICT pSrcYuv,
	                                        const UINT32* WINPR_RESTRICT pStride,
	                                        BYTE** WINPR_RESTRICT ppDstData,
	                                        UINT32* WINPR_RESTRICT pDstSize);

	struct S_H264_CONTEXT_SUBSYSTEM
	{
		const char* name;
		WINPR_ATTR_NODISCARD pfnH264SubsystemInit Init;
		pfnH264SubsystemUninit Uninit;
		WINPR_ATTR_NODISCARD pfnH264SubsystemDecompress Decompress;
		WINPR_ATTR_NODISCARD pfnH264SubsystemCompress Compress;
	};

	struct S_H264_CONTEXT
	{
		BOOL Compressor;

		UINT32 width;
		UINT32 height;

		H264_RATECONTROL_MODE RateControlMode;
		UINT32 BitRate;
		UINT32 FrameRate;
		UINT32 QP;
		UINT32 UsageType;
		UINT32 hwAccel;
		UINT32 NumberOfThreads;

		UINT32 iStride[3];
		BYTE* pOldYUVData[3];
		BYTE* pYUVData[3];

		UINT32 iYUV444Size[3];
		UINT32 iYUV444Stride[3];
		BYTE* pOldYUV444Data[3];
		BYTE* pYUV444Data[3];

		UINT32 numSystemData;
		void* pSystemData;
		const H264_CONTEXT_SUBSYSTEM* subsystem;
		YUV_CONTEXT* yuv;

		BOOL encodingBuffer;
		BOOL firstLumaFrameDone;
		BOOL firstChromaFrameDone;

		/* dma_buf 零拷贝状态：
		 * dmaBufEligible      —— 调用方在 Decompress 前置位，表示本帧允许走零拷贝交付
		 *                        （AVC420 整帧；AVC444 的 v2 双流）
		 * dmaBufRole          —— 本次交付内容的角色（H264_DMABUF_ROLE_*），供回调区分
		 *                        AVC420 整帧 / AVC444 主流 / AVC444 辅助流
		 * dmaBufAlignedWidth  —— AVC444 辅助流色度分区所用的对齐总宽（yuv.c alignedWidth）
		 * dmaBufFrameReady    —— 解码子系统输出：本帧已通过 dma_buf 交付，pYUVData 未填充
		 * dmaBufFrameDelivered—— 本帧最终确认走零拷贝，供 GDI 输出层查询后清除 */
		BOOL dmaBufEligible;
		BOOL dmaBufFrameReady;
		BOOL dmaBufFrameDelivered;
		UINT32 dmaBufRole;
		UINT32 dmaBufAlignedWidth;

		/* AVC444 只能整帧走零拷贝：两条子流都导出成功才切换过去，否则整帧
		 * 回退 CPU 合成（只交付一条会让 CPU 侧的 4:4:4 缓冲缺一半）。
		 * dmaBufAvc444State: 0=未判定, 1=可用, 2=不可用（粘性）
		 * dmaBufAvc444Miss : 本帧声明可零拷贝但导出失败的子流数 */
		UINT32 dmaBufAvc444State;
		UINT32 dmaBufAvc444Miss;

		void* lumaData;
		wLog* log;
	};

	/** @brief 把 VA-API surface 导出为 dma_buf 并交付给已注册的回调（内部接口）。
	 *
	 *  @param h264          当前解码上下文，取其 dmaBufRole / dmaBufAlignedWidth 作为
	 *                       交付元数据（AVC444 双流靠它区分主流与辅助流）
	 *  @param vaDisplay     VADisplay，以 void* 传递以避免向非 VAAPI 构建泄漏 libva 类型
	 *  @param vaSurfaceID   待导出的 VASurfaceID
	 *  @return TRUE 表示导出成功且回调已接管该帧；导出产生的 dma_buf fd 由本函数负责关闭
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_LOCAL BOOL h264_dmabuf_export_surface(H264_CONTEXT* h264, void* vaDisplay,
	                                              UINT32 vaSurfaceID);

	WINPR_ATTR_NODISCARD
	FREERDP_LOCAL BOOL avc420_ensure_buffer(H264_CONTEXT* h264, UINT32 stride, UINT32 width,
	                                        UINT32 height);

#ifdef WITH_MEDIACODEC
	extern const H264_CONTEXT_SUBSYSTEM g_Subsystem_mediacodec;
#endif
#if defined(_WIN32) && defined(WITH_MEDIA_FOUNDATION)
	extern const H264_CONTEXT_SUBSYSTEM g_Subsystem_MF;
#endif
#ifdef WITH_OPENH264
	extern const H264_CONTEXT_SUBSYSTEM g_Subsystem_OpenH264;
#endif
#ifdef WITH_VIDEO_FFMPEG
	extern const H264_CONTEXT_SUBSYSTEM g_Subsystem_libavcodec;
#endif

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_LIB_CODEC_H264_H */
