#include "freerdp/codec/region.h"
#include "freerdp/event.h"
#include "freerdp/gdi/gdi.h"
#include "freerdp/settings_keys.h"
#include <cwchar>
#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/channels/audin.h>
#include <freerdp/channels/urbdrc.h>
#include <freerdp/channels/rdpecam.h>
#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/client/disp.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/graphics.h>
#include <freerdp/log.h>
#include <freerdp/settings.h>
#include <freerdp/types.h>
#include <freerdp/update.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#include <QGuiApplication>
#include <QCursor>
#include <QImage>
#include <QPixmap>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QUrl>
#include <QClipboard>
#include <QBuffer>
#include <QMimeData>
#include <QTimer>
#include <map>

#include "qf_util.h"
#include "qf_log.h"
#include "clipboard-entry.h"
#include "rdp-view-item.h"
#include "usb-manager.h"

#define TAG CLIENT_TAG("sample")

extern "C" BOOL VCAPITYPE cliprdr_VirtualChannelEntryEx(PCHANNEL_ENTRY_POINTS_EX pEntryPoints,
                                                        PVOID pInitHandle);


/* Saved original FreeRDP addin provider for chaining */
static FREERDP_LOAD_CHANNEL_ADDIN_ENTRY_FN g_orig_addin_provider = nullptr;

/* Custom addin provider that chains to the original provider. */
static PVIRTUALCHANNELENTRY qf_addin_provider(LPCSTR pszName, LPCSTR pszSubsystem,
                                              LPCSTR pszType, DWORD dwFlags)
{
	/* Fall through to original provider */
	if (g_orig_addin_provider)
		return g_orig_addin_provider(pszName, pszSubsystem, pszType, dwFlags);
	return nullptr;
}

static std::atomic<bool> g_stopped = false;
static RdpViewItem* g_rdpViewItem = nullptr;
static std::unique_ptr<std::thread> g_freerdp_thread = nullptr;
static int g_cli_argc = 0;
static char** g_cli_argv = nullptr;
static bool g_cli_parsed = false;
static bool g_usb_cli_enabled = false; // 由 CLI（/usb:）或 .rdp 文件（usbdevicestoredirect）启用
static std::string g_saved_usb_value;  // 保存的 USB 值，用于重连时恢复
static std::vector<std::string> g_saved_drive_args;  // 保存的 /drive: 参数，用于重连时恢复
static std::shared_ptr<qf::client_t> g_client = {};
static std::unique_ptr<qf::clipboard_entry> g_clipboard_entry = nullptr;
static std::unique_ptr<USBManager> g_usbManager;
static std::atomic<bool> g_reconnectRequested{false};
static freerdp* g_instance = nullptr;
static CliprdrClientContext* g_clipboard_client_context = nullptr;
static DispClientContext* g_dispContext = nullptr;
static RdpgfxClientContext* g_gfxContext = nullptr;

/* =====================================================================
 * RDP Pointer (Cursor) Support
 *
 * Renders remote cursor shapes received via RDP Pointer Update PDUs.
 * The server sends SYSPTR_NULL to hide the cursor, SYSPTR_DEFAULT for the
 * arrow, and XOR/AND-mask bitmaps for custom pointers.
 *
 * NOTE: cursor bitmap decoding uses freerdp_image_copy_from_pointer_data()
 * (the official FreeRDP API) instead of manual XOR/AND parsing, because
 * the bitmap encoding (bottom-up, palette, RLE) is non-trivial.
 * ===================================================================== */
/* 光标位图数据：纯数据，可以在 RDP 线程生成；
 * QCursor / QPixmap 只能在 GUI 线程创建，因此不放在缓存里。 */
struct PointerSpec
{
	QImage image;
	int hotX = 0;
	int hotY = 0;
};

static std::unordered_map<rdpPointer*, PointerSpec> g_pointer_specs;
static std::mutex g_pointer_mutex;
static std::atomic<bool> g_cursor_hidden{false}; /* SYSPTR_NULL active */
/* 最近一次成功应用的服务端光标，只在 GUI 线程读写。
 * 用 optional 是为了避免在 QGuiApplication 创建之前构造 QCursor —— 那时
 * QCursor 内部的 data 指针为空，Qt 之后调用 QCursor::shape() 会直接段错误。 */
static std::optional<QCursor> g_last_rdp_cursor;
static std::atomic<uint64_t> g_last_mouse_move_ms{0}; /* steady_clock ms */

/* Position tracking for hover restore threshold.
 * When the server hides the cursor (setnull) we record the mouse position;
 * rdp_notify_mouse_moved will only restore the cursor once the pointer
 * has moved at least CURSOR_RESTORE_THRESHOLD pixels away, preventing
 * tiny sensor noise from defeating auto-hide. */
static constexpr double CURSOR_RESTORE_THRESHOLD = 3.0;
static double g_hide_pos_x = -9999;
static double g_hide_pos_y = -9999;

/**
 * Called from RdpViewItem::mouseMoveEvent / hoverMoveEvent (GUI thread)
 * on every mouse move.  If the cursor was hidden by the server (SYSPTR_NULL),
 * restore it and record the timestamp so my_pointer_setnull won't
 * immediately re-hide it.
 *
 * When the cursor is NOT hidden the function returns immediately without
 * touching g_last_mouse_move_ms — this is critical so that the 2-second
 * skip window in my_pointer_setnull can eventually expire and allow the
 * server to hide the cursor again.
 */
void rdp_notify_mouse_moved(double qx, double qy)
{
	if (!g_cursor_hidden.load(std::memory_order_acquire))
		return;

	/* Don't restore for tiny movements — require a minimum distance
	 * from the position where setnull hid the cursor.  This prevents
	 * mouse-sensor noise from defeating auto-hide. */
	double dx = qx - g_hide_pos_x;
	double dy = qy - g_hide_pos_y;
	if ((dx * dx + dy * dy) < CURSOR_RESTORE_THRESHOLD * CURSOR_RESTORE_THRESHOLD)
		return;

	/* Cursor was hidden AND moved far enough — restore it */
	auto now = std::chrono::steady_clock::now();
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	              now.time_since_epoch())
	              .count();
	g_last_mouse_move_ms.store(ms, std::memory_order_release);

	g_cursor_hidden.store(false, std::memory_order_release);
	/* 还没收到过有效光标时不能调用 setCursor：空 QCursor 会让 Qt 平台插件
	 * 在 QCursor::shape() 里解引用空指针 */
	if (g_last_rdp_cursor.has_value())
		g_rdpViewItem->setCursor(*g_last_rdp_cursor);
	else
		g_rdpViewItem->unsetCursor();
}

static BOOL my_pointer_new(rdpContext* context, rdpPointer* pointer)
{
	rdpGdi* gdi = context->gdi;

	const uint32_t w = pointer->width;
	const uint32_t h = pointer->height;

	if (w == 0 || h == 0 || w > 512 || h > 512)
	{
		return TRUE;
	}

	/* Allocate temporary buffer for decoded pixel data (BGRA32 = 4 Bpp) */
	const uint32_t stride = w * 4;
	const size_t bufSize = static_cast<size_t>(stride) * h;
	BYTE* data = static_cast<BYTE*>(winpr_aligned_malloc(bufSize ? bufSize : 1, 16));
	if (!data)
	{
		qf::log::error("rdp/pointer", "alloc {} bytes failed", bufSize);
		return FALSE;
	}

	/* Use FreeRDP's official pointer decoder — handles all XOR/AND formats */
	if (!freerdp_image_copy_from_pointer_data(
	        data, PIXEL_FORMAT_BGRA32, stride, 0, 0, w, h,
	        pointer->xorMaskData, pointer->lengthXorMask,
	        pointer->andMaskData, pointer->lengthAndMask,
	        pointer->xorBpp, &gdi->palette))
	{
		qf::log::warn("rdp/pointer", "freerdp_image_copy_from_pointer_data failed");
		winpr_aligned_free(data);
		return TRUE; /* skip, not fatal */
	}

	/* 这里只缓存位图数据（QImage 是纯数据容器，可在 RDP 线程创建）；
	 * QPixmap / QCursor 必须留到 GUI 线程再构造（见 my_pointer_set），
	 * 否则跨线程初始化会得到内部指针为空的 QCursor，随后段错误。 */
	PointerSpec spec;
	spec.image = QImage(data, static_cast<int>(w), static_cast<int>(h),
	                    static_cast<int>(stride), QImage::Format_ARGB32)
	                 .copy(); /* 深拷贝，解耦临时缓冲区 */
	spec.hotX = static_cast<int>(pointer->xPos);
	spec.hotY = static_cast<int>(pointer->yPos);

	{
		std::lock_guard<std::mutex> lock(g_pointer_mutex);
		g_pointer_specs[pointer] = std::move(spec);
	}

	winpr_aligned_free(data);

	return TRUE;
}

static void my_pointer_free(rdpContext* context, rdpPointer* pointer)
{
	WINPR_UNUSED(context);
	std::lock_guard<std::mutex> lock(g_pointer_mutex);
	g_pointer_specs.erase(pointer);
}

static BOOL my_pointer_set(rdpContext* context, rdpPointer* pointer)
{
	WINPR_UNUSED(context);
	QMetaObject::invokeMethod(g_rdpViewItem,
		[ptr = pointer]()
		{
			/* QPixmap / QCursor 只能在 GUI 线程（本 lambda 所在线程）构造。
			 * 在 RDP 线程构造会得到内部数据指针为空的 QCursor，Qt 平台
			 * 插件随后调用 QCursor::shape() 会直接段错误。 */
			PointerSpec spec;
			{
				std::lock_guard<std::mutex> lock(g_pointer_mutex);
				auto it = g_pointer_specs.find(ptr);
				if (it == g_pointer_specs.end())
				{
					qf::log::warn("rdp/pointer", "set: cursor {} not in cache", fmt::ptr(ptr));
					return;
				}
				spec = it->second; /* QImage 隐式共享，拷贝很轻 */
			}

			if (spec.image.isNull())
			{
				qf::log::warn("rdp/pointer", "set: empty cursor image for {}", fmt::ptr(ptr));
				return;
			}

			g_last_rdp_cursor.emplace(QPixmap::fromImage(spec.image), spec.hotX, spec.hotY);
			g_cursor_hidden.store(false, std::memory_order_release);
			g_rdpViewItem->setCursor(*g_last_rdp_cursor);
		},
		Qt::QueuedConnection);
	return TRUE;
}

static BOOL my_pointer_setnull(rdpContext* context)
{
	WINPR_UNUSED(context);

	/* If the user moved the mouse within the last 2 seconds, don't hide the
	 * cursor.  This prevents the race where:
	 *   mouse move → restore cursor → send PTR_FLAGS_MOVE → server replies
	 *   SYSPTR_NULL → cursor hidden again before user sees it.
	 * The 2 s window ensures the cursor stays visible while the user is
	 * actively using the mouse, even if the server aggressively hides it
	 * (e.g. fullscreen video). */
	{
		auto now = std::chrono::steady_clock::now();
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		              now.time_since_epoch())
		              .count();
		auto last = g_last_mouse_move_ms.load(std::memory_order_acquire);
		if (last != 0 && ms - last < 2000)
		{
			return TRUE;
		}
	}

	g_cursor_hidden.store(true, std::memory_order_release);
	QMetaObject::invokeMethod(g_rdpViewItem,
		[]()
		{
			/* Record the current mouse position so hoverMoveEvent
			 * can require a minimum travel distance before restoring. */
			QPointF local = g_rdpViewItem->mapFromGlobal(QCursor::pos());
			g_hide_pos_x = local.x();
			g_hide_pos_y = local.y();

			/* 空白光标同样必须在 GUI 线程构造：首次调用时创建并缓存 */
			static const QCursor blank = [] {
				QPixmap pixmap(1, 1);
				pixmap.fill(Qt::transparent);
				return QCursor(pixmap, 0, 0);
			}();
			g_rdpViewItem->setCursor(blank);
		},
		Qt::QueuedConnection);
	return TRUE;
}

static BOOL my_pointer_setdefault(rdpContext* context)
{
	WINPR_UNUSED(context);
	g_cursor_hidden.store(false, std::memory_order_release);
	QMetaObject::invokeMethod(g_rdpViewItem,
		[]()
		{
			g_rdpViewItem->unsetCursor();
		},
		Qt::QueuedConnection);
	return TRUE;
}

static BOOL my_pointer_setposition(rdpContext* context, UINT32 x, UINT32 y)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	/* Qt manages cursor position natively — nothing to do. */
	return TRUE;
}

static RECTANGLE_16 scale_frame(rdpContext* context, const RECTANGLE_16* rect)
{
	uint32_t hw = freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth);
	uint32_t hh = freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight);
	uint32_t cw = g_client->view_width_;
	uint32_t ch = g_client->view_height_;
	RECTANGLE_16 rect16 = *rect; // copy rect to rect16

	if (cw == 0)
		cw = hw;
	if (ch == 0)
		ch = hh;

	if (cw != hw || hh != ch)
	{
		rect16.left = rect->left * cw / hw;
		rect16.right = rect->right * cw / hw;
		rect16.top = rect->top * ch / hh;
		rect16.bottom = rect->bottom * ch / hh;
	}

	return rect16;
}

static BOOL noop_begin_paint(rdpContext* context)
{
	WINPR_UNUSED(context);
	return TRUE;
}

static BOOL noop_end_paint(rdpContext* context)
{
	rdpGdi* gdi = context->gdi;

	HGDI_DC hdc = gdi->primary->hdc;
	HGDI_WND hwnd = hdc->hwnd;
	REGION16 region16;

	if (!hwnd || hwnd->invalid->null == TRUE)
		return TRUE;

	region16_init(&region16);

	HGDI_RGN cinvalid = hwnd->cinvalid;
	for (int i = 0; i < hwnd->ninvalid; ++i)
	{
		RECTANGLE_16 rect;
		rect.left = cinvalid[i].x;
		rect.top = cinvalid[i].y;
		rect.right = cinvalid[i].x + cinvalid[i].w;
		rect.bottom = cinvalid[i].y + hwnd->cinvalid[i].h;
		region16_union_rect(&region16, &region16, &rect);
	}

	const RECTANGLE_16* rect = nullptr;
	if (!region16_is_empty(&region16))
	{
		rect = region16_extents(static_cast<const REGION16*>(&region16));
	}

	if (rect)
	{
		/*
		 * 不再阻塞渲染：缩放期间让旧帧拉伸填充窗口，消除长时间黑边。
		 * 虽然拉伸帧不清晰，但视觉效果远好于几秒黑边。
		 * 等 disp resize + GFX reset 完成后，新分辨率帧会恢复正常显示。
		 */

		RECTANGLE_16 update_rect = scale_frame(context, rect);

		/*
		 * DIAG: log dirty rect coverage.  The dirty rect should cover the
		 * full RDP resolution after a GFX_RESET.  If it's smaller, the
		 * GFX decoder only processed partial tiles → DMA-BUF has missing
		 * pixel data at undecoded tile positions.
		 */

	int rx = update_rect.left;
		int ry = update_rect.top;
		int rw = update_rect.right - update_rect.left;
		int rh = update_rect.bottom - update_rect.top;

		/*
		 * Copy frame data from GDI buffer to staging buffer on the
		 * FreeRDP thread, while the data is guaranteed to be stable
		 * (EndPaint just completed).  Then queue a GUI thread update.
		 *
		 * 本帧若已经由 dma_buf 零拷贝交付（或渲染已经切到 external 纹理），
		 * 就跳过这次拷贝：surface->data / primary_buffer 里没有这次解码的
		 * 数据，拷上去只会是过期内容覆盖掉正在显示的零拷贝帧。
		 */
		if (!g_rdpViewItem->skipCpuFrameCopy())
		{
			g_rdpViewItem->copyFrameData(gdi->primary_buffer, gdi->stride,
			                             rx, ry, rw, rh);
		}
		QMetaObject::invokeMethod(
		    g_rdpViewItem,
		    [gdi, rx, ry, rw, rh]() {
			    g_rdpViewItem->updateGdiFrame(gdi, rx, ry, rw, rh);
		    });
	}
	region16_uninit(&region16);

	return TRUE;
}

static BOOL noop_desktop_resize(rdpContext* context)
{
	rdpGdi* gdi = context->gdi;
	rdpSettings* settings = context->settings;
	uint32_t newW = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	uint32_t newH = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

	/* 瘦客户机专用：窗口固定全屏，无客户端发起的动态分辨率调整，
	 * 服务器 GFX_RESET 均为会话级重置，直接按服务器尺寸重建渲染缓冲。 */
	qf::log::info("rdp/desktop-resize", "resize to {}x{} (gfx={})", newW, newH,
	              gdi->gfx ? "active" : "none");

	/* No special suppressOutput handling needed without DMA-BUF.
	 * gdi_resize handles the buffer; we just resize the staging buffer. */
	if (!gdi->gfx)
	{
		if (!gdi_resize(gdi, newW, newH))
		{
			return FALSE;
		}
	}
	else
	{
		qf::log::info("rdp/desktop-resize",
		              "GFX active, skipping gdi_resize (already done by gdi_ResetGraphics)");
	}

	/*
	 * Update view dimensions so that scale_frame() in noop_end_paint sees
	 * cw==hw and ch==hh and does NOT apply scaling.  Without this, the
	 * stale initial view_width_ (e.g. 1920) would cause scale_frame to
	 * expand 904x635 dirty rects to 1920x1010, leading to out-of-bounds
	 * reads from gdi->primary_buffer â garbled/nested display.
	 */
	g_client->view_width_ = newW;
	g_client->view_height_ = newH;

	/* Resize staging buffer synchronously on RDP thread so
	 * copyFrameData always sees matching strides. */
	g_rdpViewItem->resizeStagingBuffer(newW, newH);
	/* Dispatch GUI-thread-only work via invokeMethod. */
	QMetaObject::invokeMethod(g_rdpViewItem, [=]() {
		g_rdpViewItem->notifyFrameResized();
	}, Qt::QueuedConnection);

	/* With no DMA-BUF, gdi_resize handles the buffer swap. */

	qf::log::info("rdp/desktop-resize", "resize complete");

	/* Update RdpViewItem's exposed RDP geometry for QML poll logging */
	if (g_rdpViewItem)
	{
		g_rdpViewItem->setRdpGeometry(static_cast<int>(newW), static_cast<int>(newH));

		/* DEBUG: after GFX_RESET, check if the new RDP resolution matches
		 * the current window size (aligned).  If not, the display will be
		 * misaligned until something triggers another resize.
		 * GFX_RESET 返回的是物理分辨率，g_rdpViewItem->width/height 是
		 * 设备无关像素，乘以 DPR 转为物理像素后再对齐比较。 */
		double cmpDpr = 1.0;
		if (auto* cmpWin = g_rdpViewItem->window())
			cmpDpr = cmpWin->devicePixelRatio();
		int winW = static_cast<int>(std::round(g_rdpViewItem->width() * cmpDpr));
		int winH = static_cast<int>(std::round(g_rdpViewItem->height() * cmpDpr));
		uint32_t alignedWinW = (static_cast<uint32_t>(std::max(winW, 0)) + 3) & ~3u;
		uint32_t alignedWinH = (static_cast<uint32_t>(std::max(winH, 0)) + 3) & ~3u;
		if (alignedWinW >= 640 && alignedWinH >= 480 &&
		    (newW != alignedWinW || newH != alignedWinH))
		{
			qf::log::warn("rdp/resize/dbg",
			    "GFX_RESET done but RDP {}x{} != window aligned {}x{} (window={}x{}) "
			    "— display may be out of sync, waiting for next resize trigger",
			    newW, newH, alignedWinW, alignedWinH, winW, winH);
		}
		else if (alignedWinW >= 640 && alignedWinH >= 480)
		{
			qf::log::debug("rdp/resize/dbg",
			    "GFX_RESET done: RDP {}x{} matches window aligned {}x{} (window={}x{}) ✓",
			    newW, newH, alignedWinW, alignedWinH, winW, winH);
		}
	}

	return TRUE;
}

static BOOL noop_bitmap_update(rdpContext* context, const BITMAP_UPDATE* bitmap)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(bitmap);
	return TRUE;
}

static BOOL noop_palette_update(rdpContext* context, const PALETTE_UPDATE* palette)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(palette);
	return TRUE;
}

static BOOL noop_play_sound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(play_sound);
	return TRUE;
}

static BOOL noop_keyboard_set_indicators(rdpContext* context, UINT16 led_flags)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(led_flags);
	return TRUE;
}

static BOOL noop_keyboard_set_ime_status(rdpContext* context, UINT16 imeId, UINT32 imeState,
                                         UINT32 imeConvMode)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(imeId);
	WINPR_UNUSED(imeState);
	WINPR_UNUSED(imeConvMode);
	return TRUE;
}

static void qf_copy_file_descriptor_name(FILEDESCRIPTORW* descriptor, const QString& displayName)
{
	if (!descriptor)
		return;

	const qsizetype maxChars = static_cast<qsizetype>(ARRAYSIZE(descriptor->cFileName) - 1);
	const QString clippedName = displayName.left(static_cast<int>(maxChars));
	const ushort* utf16 = clippedName.utf16();

	for (qsizetype i = 0; i < clippedName.size(); ++i)
		descriptor->cFileName[i] = static_cast<WCHAR>(utf16[i]);
	descriptor->cFileName[clippedName.size()] = 0;
}


UINT qf_CliprdrServerFormatListCallBack(CliprdrClientContext* context,
                                        const CLIPRDR_FORMAT_LIST* formatList)
{
	if (!g_client->clipboard_format_from_remote_.empty())
		g_client->clipboard_format_from_remote_.clear();

	qf::log::info("cliprdr/format-list", "server advertised {} format(s)", formatList->numFormats);
	for (UINT32 i = 0; i < formatList->numFormats; ++i)
	{
		const char* name = formatList->formats[i].formatName ? formatList->formats[i].formatName : "";
		g_client->clipboard_format_from_remote_[formatList->formats[i].formatId] = name;
		qf::log::debug("cliprdr/format-list", "remote[{}] id={} name={}", i,
		                formatList->formats[i].formatId, name);
	}

	auto requestRemoteFormat = [&](UINT32 formatId, const char* formatName)
	{
		CLIPRDR_FORMAT_DATA_REQUEST req = {};
		req.requestedFormatId = formatId;

		g_client->requested_remote_format_id_ = formatId;
		g_client->requested_remote_format_name = formatName ? formatName : "";

		context->ClientFormatDataRequest(context, &req);
	};

	if (g_client->clipboard_format_from_remote_.contains(CF_UNICODETEXT))
	{
		qf::log::info("cliprdr/format-select", "request remote CF_UNICODETEXT");
		requestRemoteFormat(CF_UNICODETEXT, nullptr);
		return CHANNEL_RC_OK;
	}

	for (UINT32 i = 0; i < formatList->numFormats; ++i)
	{
		const CLIPRDR_FORMAT* format = &formatList->formats[i];
		const char* name = format->formatName;
		if (name && !strcmp(name, "PNG"))
		{
			qf::log::info("cliprdr/format-select", "request remote PNG id={}", format->formatId);
			requestRemoteFormat(format->formatId, name);
			return CHANNEL_RC_OK;
		}

		if (name && !strcmp(name, qf::CLIPBOARD_FORMAT_FILE_NAME))
		{
			qf::log::info("cliprdr/format-select", "request remote FileGroupDescriptorW id={}",
			              format->formatId);
			requestRemoteFormat(format->formatId, qf::CLIPBOARD_FORMAT_FILE_NAME);
			return CHANNEL_RC_OK;
		}
	}

	if (g_client->clipboard_format_from_remote_.contains(CF_DIBV5))
	{
		qf::log::info("cliprdr/format-select", "request remote CF_DIBV5");
		requestRemoteFormat(CF_DIBV5, nullptr);
		return CHANNEL_RC_OK;
	}

	if (g_client->clipboard_format_from_remote_.contains(CF_DIB))
	{
		qf::log::info("cliprdr/format-select", "request remote CF_DIB");
		requestRemoteFormat(CF_DIB, nullptr);
		return CHANNEL_RC_OK;
	}

	qf::log::debug("cliprdr/format-select", "no supported remote clipboard format");
	return CHANNEL_RC_OK;
}

UINT qf_CliprdrServerFormatDataResponseCallBack(
    CliprdrClientContext* context, const CLIPRDR_FORMAT_DATA_RESPONSE* formatDataResponse)
{
	if (!context || !formatDataResponse)
	{
		qf::log::warn("cliprdr/data-response", "invalid clipboard data response");
		return ERROR_INVALID_PARAMETER;
	}

	if (formatDataResponse->common.msgFlags != CB_RESPONSE_OK)
	{
		qf::log::warn("cliprdr/data-response", "remote request failed formatId={} name={}",
		             g_client->requested_remote_format_id_, g_client->requested_remote_format_name);
		return CHANNEL_RC_OK;
	}

	const UINT32 requestedFormatId = g_client->requested_remote_format_id_;

	if (g_client->requested_remote_format_name == qf::CLIPBOARD_FORMAT_FILE_NAME)
	{
		UINT32 fileCount = 0;
		FILEDESCRIPTORW* fds = NULL;

		UINT32 error = cliprdr_parse_file_list(formatDataResponse->requestedFormatData,
		                                       formatDataResponse->common.dataLen,
		                                       &fds, &fileCount);
		if (error == CHANNEL_RC_OK)
		{
			std::vector<qf::clipboard_info_file_t> remoteFiles;
			remoteFiles.reserve(fileCount);
			for (UINT32 i = 0; i < fileCount; ++i)
			{
				FILEDESCRIPTORW* descriptor = &fds[i];
				const QString displayName =
				    QString::fromUtf16(reinterpret_cast<const char16_t*>(descriptor->cFileName));
				const uint64_t fileTotal =
				    (uint64_t(descriptor->nFileSizeHigh) << 32) | descriptor->nFileSizeLow;
				const DWORD attribute = descriptor->dwFileAttributes;
				const bool isDirectory = (attribute & FILE_ATTRIBUTE_DIRECTORY) != 0;

				qf::clipboard_info_file_t fileInfo;
				fileInfo.display_name_ = displayName;
				fileInfo.local_path_ = displayName;
				fileInfo.total_ = fileTotal;
				fileInfo.is_directory_ = isDirectory;
				remoteFiles.push_back(fileInfo);
			}

			if (g_clipboard_entry)
				g_clipboard_entry->enqueue_remote_file_list(context, remoteFiles);
		}
		else
		{
			qf::log::warn("cliprdr/file-list", "failed to parse remote file list error={}", error);
		}
		free(fds);
	}
	else
	{
		QByteArray clipboardData(reinterpret_cast<const char*>(formatDataResponse->requestedFormatData),
								static_cast<qsizetype>(formatDataResponse->common.dataLen));
		const QString requestedFormatName = QString::fromStdString(g_client->requested_remote_format_name);
		QMetaObject::invokeMethod(g_rdpViewItem, [clipboardData, requestedFormatId, requestedFormatName]() {
			g_rdpViewItem->updateClipboardDataFromRemote(clipboardData, requestedFormatId,
														requestedFormatName);
		}, Qt::QueuedConnection);

	}

	qf::log::debug("cliprdr/data-response", "received {} byte(s)",
	               formatDataResponse->common.dataLen);
	return CHANNEL_RC_OK;
}

UINT qf_CliprdrServerFormatListResponseCallBack(
    CliprdrClientContext* context, const CLIPRDR_FORMAT_LIST_RESPONSE* formatListResponse)
{
	return CHANNEL_RC_OK;
}

UINT qf_CliprdrServerFormatDataRequestCallBack(CliprdrClientContext* context,
                                               const CLIPRDR_FORMAT_DATA_REQUEST* formatDataRequest)
{
	if (!context || !formatDataRequest)
	{
		qf::log::warn("cliprdr/data-request", "invalid clipboard data request");
		return ERROR_INVALID_PARAMETER;
	}

	const QMimeData* mimeData = QGuiApplication::clipboard()->mimeData();
	if (!mimeData)
	{
		qf::log::warn("cliprdr/data-request", "no local clipboard data available");
		return CHANNEL_RC_OK;
	}

	qf::log::info("cliprdr/data-request", "server requested formatId={}",
	              formatDataRequest->requestedFormatId);

	auto RemoteFormatDataResponse = [&](const BYTE* rawData, UINT32 dataLen) {
		CLIPRDR_FORMAT_DATA_RESPONSE req = {};
		req.common.msgFlags = CB_RESPONSE_OK;
		req.common.dataLen = dataLen;
		req.requestedFormatData = rawData;

		context->ClientFormatDataResponse(context, &req);
		qf::log::debug("cliprdr/data-request", "respond formatId={} bytes={}",
		               formatDataRequest->requestedFormatId, dataLen);
	};

	auto RemoteFormatDataFail = [&]() {
		CLIPRDR_FORMAT_DATA_RESPONSE req = {};
		req.common.msgFlags = CB_RESPONSE_FAIL;
		req.common.dataLen = 0;
		req.requestedFormatData = nullptr;

		context->ClientFormatDataResponse(context, &req);
		qf::log::warn("cliprdr/data-request", "unsupported formatId={}",
		             formatDataRequest->requestedFormatId);
	};

	if (mimeData->hasText() && formatDataRequest->requestedFormatId == CF_UNICODETEXT)
	{
		const QString text = mimeData->text();
		const char16_t* rawData = reinterpret_cast<const char16_t*>(text.utf16());
		UINT32 dataLen = (std::char_traits<char16_t>::length(rawData) + 1) * sizeof(char16_t); // 16bit char
		RemoteFormatDataResponse(reinterpret_cast<const BYTE*>(rawData), dataLen);

		qf::log::debug("cliprdr/data-request", "sent text formatId={} chars={}",
		               formatDataRequest->requestedFormatId, mimeData->text().size());
	}
	else if (mimeData->hasImage() && formatDataRequest->requestedFormatId == CF_DIB)
	{
		auto image = qvariant_cast<QImage>(mimeData->imageData());
		if (image.isNull())
		{
			qf::log::warn("cliprdr/data-request", "no local clipboard image available");
			return CHANNEL_RC_OK;
		}

		QByteArray bmp;
		QBuffer buffer(&bmp);
		buffer.open(QIODevice::WriteOnly);
		if (!image.save(&buffer, "BMP"))
		{
			qf::log::warn("cliprdr/data-request", "failed to encode clipboard image as DIB");
			return CHANNEL_RC_OK;
		}

		QByteArray dib = bmp.mid(14);	// skip 14 bytes of BMP header

		RemoteFormatDataResponse(reinterpret_cast<const BYTE*>(dib.constData()),
		                         static_cast<UINT32>(dib.size()));
		qf::log::debug("cliprdr/data-request", "sent DIB formatId={} bytes={}",
		               formatDataRequest->requestedFormatId, dib.size());
	}
	else if (mimeData->hasImage() && formatDataRequest->requestedFormatId == qf::CLIPBOARD_FORMAT_PNG)
	{
		auto image = qvariant_cast<QImage>(mimeData->imageData());
		if (image.isNull())
		{
			qf::log::warn("cliprdr/data-request", "no local clipboard image available");
			return CHANNEL_RC_OK;
		}

		QByteArray pngData;
		QBuffer buffer(&pngData);
		buffer.open(QIODevice::WriteOnly);
		if (!image.save(&buffer, "PNG"))
		{
			qf::log::warn("cliprdr/data-request", "failed to encode clipboard image as PNG");
			return CHANNEL_RC_OK;
		}

		RemoteFormatDataResponse(reinterpret_cast<const BYTE*>(pngData.constData()),
		                         static_cast<UINT32>(pngData.size()));
		qf::log::debug("cliprdr/data-request", "sent PNG formatId={} bytes={}",
		               formatDataRequest->requestedFormatId, pngData.size());
	}
	else if (mimeData->hasUrls() && formatDataRequest->requestedFormatId == qf::CLIPBOARD_FORMAT_FILE)
	{
		std::vector<qf::clipboard_info_file_t> filesCopy;
		{
			std::lock_guard<std::mutex> lock(g_client->clipboard_info_files_mutex_);
			filesCopy = g_client->clipboard_info_files_;
		}

		const size_t fileCount = filesCopy.size();
		if (fileCount == 0)
		{
			qf::log::warn("cliprdr/file-list", "no local file list for FileGroupDescriptorW request");
			RemoteFormatDataFail();
			return CHANNEL_RC_OK;
		}

		std::vector<FILEDESCRIPTORW> fds(fileCount);
		for (size_t i = 0; i < fileCount; ++i)
		{
			const auto& file_info = filesCopy[i];
			const UINT64 fileSize = file_info.is_directory_ ? 0 : file_info.total_;
			fds[i].nFileSizeLow = static_cast<DWORD>(fileSize & 0xFFFFFFFFULL);
			fds[i].nFileSizeHigh = static_cast<DWORD>((fileSize >> 32) & 0xFFFFFFFFULL);
			fds[i].dwFlags = FD_FILESIZE | FD_ATTRIBUTES;
			fds[i].dwFileAttributes = file_info.is_directory_ ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
			qf_copy_file_descriptor_name(&fds[i], file_info.display_name_);
		}

		UINT32 flags = CB_STREAM_FILECLIP_ENABLED;
		if (g_client->cliprdr_file_context_)
		{
			const UINT32 remoteFlags = cliprdr_file_context_remote_get_flags(g_client->cliprdr_file_context_);
			if (remoteFlags & CB_STREAM_FILECLIP_ENABLED)
				flags = remoteFlags;
		}

		BYTE* serialize_data = nullptr;
		UINT32 serialize_data_size = 0;
		const UINT error = cliprdr_serialize_file_list_ex(flags, fds.data(), static_cast<UINT32>(fileCount),
		                                                  &serialize_data, &serialize_data_size);
		if (error || !serialize_data || serialize_data_size == 0)
		{
			qf::log::warn("cliprdr/file-list", "failed to serialize file list error={}", error);
			free(serialize_data);
			RemoteFormatDataFail();
			return CHANNEL_RC_OK;
		}

		RemoteFormatDataResponse(serialize_data, serialize_data_size);
		qf::log::info("cliprdr/file-list", "sent FileGroupDescriptorW files={} bytes={}", fileCount,
		              serialize_data_size);
		free(serialize_data);
	}
	else
	{
		RemoteFormatDataFail();
	}

	return CHANNEL_RC_OK;
}
UINT qf_CliprdrMonitorReadyCallback(CliprdrClientContext* context, const CLIPRDR_MONITOR_READY* monitorReady)
{
    g_client->cliprdr_client_context_ = context;
    qf::log::info("cliprdr/monitor", "monitor ready");

	CLIPRDR_CAPABILITIES capabilities = {};
	CLIPRDR_GENERAL_CAPABILITY_SET generalCapabilitySet = {};
	capabilities.cCapabilitiesSets = 1;
	capabilities.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&generalCapabilitySet);
	generalCapabilitySet.capabilitySetType = CB_CAPSTYPE_GENERAL;
	generalCapabilitySet.capabilitySetLength = 12;
	generalCapabilitySet.version = CB_CAPS_VERSION_2;
	generalCapabilitySet.generalFlags = CB_USE_LONG_FORMAT_NAMES | CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS;

	UINT rc = context->ClientCapabilities(context, &capabilities);
	if (rc != CHANNEL_RC_OK)
		return rc;

	CLIPRDR_FORMAT_LIST formatList = {};
	return context->ClientFormatList(context, &formatList);
}

UINT qf_ServerFileContentsRequest(CliprdrClientContext* context, 
	                                  const CLIPRDR_FILE_CONTENTS_REQUEST* request)
{
	if (!g_clipboard_entry)
		return ERROR_INVALID_PARAMETER;
	return g_clipboard_entry->server_file_contents_request(context, request);
}

UINT qf_ServerFileContentsResponse(CliprdrClientContext* context,
                                   const CLIPRDR_FILE_CONTENTS_RESPONSE* response)
{
	if (!g_clipboard_entry)
		return ERROR_INVALID_PARAMETER;
	return g_clipboard_entry->server_file_contents_response(context, response);
}


void qt_clipboard_channel_init(CliprdrClientContext* clipboard)
{
	if (!clipboard)
	{
		qf::log::error("cliprdr/init", "clipboard channel init failed: null context");
		return;
	}

	g_client->clipboard_system_ = ClipboardCreate();
	if (!g_client->clipboard_system_)
	{
		qf::log::error("cliprdr/init", "WinPR clipboard system init failed");
		return;
	}

	if (!g_client->cliprdr_file_context_)
		g_client->cliprdr_file_context_ = cliprdr_file_context_new(g_client.get());
	if (!g_client->cliprdr_file_context_)
	{
		qf::log::error("cliprdr/init", "file context allocation failed");
		return;
	}

    clipboard->MonitorReady = qf_CliprdrMonitorReadyCallback;

	clipboard->ServerFormatList = qf_CliprdrServerFormatListCallBack;
	clipboard->ServerFormatListResponse = qf_CliprdrServerFormatListResponseCallBack;

    clipboard->ServerFormatDataRequest = qf_CliprdrServerFormatDataRequestCallBack;
    clipboard->ServerFormatDataResponse = qf_CliprdrServerFormatDataResponseCallBack;

	if(!cliprdr_file_context_init(g_client->cliprdr_file_context_, clipboard))
	{
		qf::log::error("cliprdr/init", "file context init failed");
		return;
	}

	if (!g_clipboard_entry)
		g_clipboard_entry = std::make_unique<qf::clipboard_entry>(g_client);
	clipboard->ServerFileContentsRequest = qf_ServerFileContentsRequest;
	clipboard->ServerFileContentsResponse = qf_ServerFileContentsResponse;
}

void qf_channel_connected_callback(void* context, const ChannelConnectedEventArgs* event)
{
	qf::log::info("channel/connect", "connected name={} interface={}", event->name, fmt::ptr(event->pInterface));

	/* Forward to FreeRDP common handler for standard channels (GFX, disp, etc.) */
	freerdp_client_OnChannelConnectedEventHandler(context, event);

	if (!strcmp(event->name, CLIPRDR_SVC_CHANNEL_NAME))
	{
		qf::log::info("cliprdr/init", "initializing clipboard channel");
		qt_clipboard_channel_init(static_cast<CliprdrClientContext*>(event->pInterface));
	}

	if (g_gfxContext == nullptr &&
	    strcmp(event->name, RDPGFX_DVC_CHANNEL_NAME) == 0)
	{
		g_gfxContext = static_cast<RdpgfxClientContext*>(event->pInterface);
		qf::log::info("gfx/init", "GFX context saved");
	}

	/* Save disp context only.  Dynamic resolution (window-resize driven
	 * disp layout updates) has been removed for the thin-client profile:
	 * the session always connects at the fullscreen size set in
	 * pre_connect(). */
	if (strcmp(event->name, DISP_DVC_CHANNEL_NAME) == 0)
	{
		g_dispContext = static_cast<DispClientContext*>(event->pInterface);
		qf::log::warn("disp/init", ">>> display control context saved <<<");
	}
}

void qf_channel_disconnected_callback(void* context, const ChannelDisconnectedEventArgs* event)
{
	freerdp_client_OnChannelDisconnectedEventHandler(context, event);
}

static void qf_print_static_channels(rdpSettings* settings)
{
	const UINT32 count = freerdp_settings_get_uint32(settings, FreeRDP_StaticChannelCount);
	qf::log::debug("channel/static", "count={}", count);

	for (UINT32 i = 0; i < count; ++i)
	{
		const ADDIN_ARGV* args = static_cast<const ADDIN_ARGV*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_StaticChannelArray, i));

		if (args && (args->argc > 0))
			qf::log::debug("channel/static", "channel[{}]={}", i, args->argv[0]);
	}
}

static BOOL qf_load_cliprdr_addin(freerdp* instance)
{
	if (!instance || !instance->context || !instance->context->channels || !instance->context->settings)
		return FALSE;

	rdpSettings* settings = instance->context->settings;
	const char* const args[] = { CLIPRDR_SVC_CHANNEL_NAME };

	if (!freerdp_static_channel_collection_find(settings, CLIPRDR_SVC_CHANNEL_NAME))
	{
		if (!freerdp_client_add_static_channel(settings, 1, args))
		{
			qf::log::error("cliprdr/load", "failed to add static channel");
			return FALSE;
		}
	}

	ADDIN_ARGV* cliprdrArgs = freerdp_static_channel_collection_find(
	    settings, CLIPRDR_SVC_CHANNEL_NAME);
	if (!cliprdrArgs)
	{
		qf::log::error("cliprdr/load", "static channel args missing after add");
		return FALSE;
	}

	qf_print_static_channels(settings);

	const int rc = freerdp_channels_client_load_ex(instance->context->channels, settings,
	                                               cliprdr_VirtualChannelEntryEx, cliprdrArgs);
	if (rc != CHANNEL_RC_OK)
	{
		qf::log::error("cliprdr/load", "failed to load channel add-in rc={}", rc);
		return FALSE;
	}

	qf::log::info("cliprdr/load", "channel add-in loaded");
	return TRUE;
}

/* Forward declaration - exported from libfreerdp-client3.so */
extern "C" BOOL freerdp_client_load_addins(rdpChannels* channels, rdpSettings* settings);

static BOOL my_load_channels(freerdp* instance)
{
	if (!instance || !instance->context || !instance->context->channels || !instance->context->settings)
		return FALSE;

	rdpSettings* settings = instance->context->settings;

	/* Delegate to FreeRDP's built-in addin loader which handles:
	 *   - Loading drdynvc as static channel (DVC manager)
	 *   - Loading cliprdr, rdpsnd and other static channels via addin provider chain
	 *   - Loading all static channels via addin provider chain */
	if (!freerdp_client_load_addins(instance->context->channels, settings))
	{
		qf::log::error("channels/load", "freerdp_client_load_addins failed");
		return FALSE;
	}

	/* Verify channel registration */
	UINT32 chCount = freerdp_settings_get_uint32(settings, FreeRDP_ChannelCount);
	qf::log::debug("channel/register", "ChannelDefArray has {} channels", chCount);
	for (UINT32 i = 0; i < chCount; i++)
	{
		const CHANNEL_DEF* ch = (const CHANNEL_DEF*)freerdp_settings_get_pointer_array(
		    settings, FreeRDP_ChannelDefArray, i);
		if (ch)
			qf::log::debug("channel/register", "  channel[{}]={} options=0x{:08x}",
			               i, ch->name, ch->options);
	}

	return TRUE;
}

// 1. 预连接回调函数，在这里配置所有连接参数
static BOOL my_pre_connect(freerdp* instance)
{
	rdpSettings* settings = instance->context->settings;

	qf::log::info("rdp/pre-connect", "configuring connection settings");

	// Enable FreeRDP's own transport/connect debug logging via WLog
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.transport"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.nego"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.tcp"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.gateway.tsg"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.gateway.http"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.gateway.rpc"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.gateway.rdg"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.core.gateway.ntlm"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.channels.audin.client"), WLOG_WARN);
	WLog_SetLogLevel(WLog_Get("com.freerdp.channels.audin.client.pulse"), WLOG_WARN);

	// 清除之前连接遗留的设备/动态通道配置，防止重连时重复注册
	freerdp_device_collection_free(settings);
	freerdp_dynamic_channel_collection_free(settings);

	// FreeRDP defaults to enabling clipboard; disable before CLI parsing
	// so that /clipboard or redirectclipboard can re-enable it.
	// Without /clipboard, clipboard stays disabled.
	freerdp_settings_set_bool(settings, FreeRDP_RedirectClipboard, FALSE);

	// 解析命令行参数（仅首次连接时执行，重连时跳过）
	// 必须在 freerdp_device_collection_free() 之后执行，
	// 否则 CLI/.rdp 添加的 drive 设备会被清除。
	if (!g_cli_parsed && g_cli_argc > 1)
	{
		int status = freerdp_client_settings_parse_command_line(
			settings, g_cli_argc, g_cli_argv, FALSE);
		if (status < 0)
		{
			qf::log::error("rdp/pre-connect",
			               "command-line parsing failed (status=%d)", status);
			freerdp_client_settings_command_line_status_print(
				settings, status, g_cli_argc, g_cli_argv);
			return FALSE;
		}
		qf::log::info("rdp/pre-connect",
		              "command-line arguments parsed successfully");
		g_cli_parsed = true;

		// 检测 CLI 或 .rdp 文件是否启用了 USB 重定向。
		// 必须在 CLI 解析之后（urbrdc 被加入 collection）但在 collection_free 之前检测。
		// 注意：此时 collection 已在函数开头被 free，CLI 解析重新添加了 urbdrc。
		// 此检测仅执行一次，结果持久化在 g_usb_cli_enabled 中供重连使用。
		ADDIN_ARGV* usbDvc =
		    freerdp_dynamic_channel_collection_find(settings, URBDRC_CHANNEL_NAME);
		g_usb_cli_enabled = (usbDvc != nullptr);
		if (g_usb_cli_enabled)
		{
			qf::log::info("rdp/pre-connect",
			              "USB redirect enabled by CLI/.rdp file");
			// 保存 USB 值用于重连恢复
			g_saved_usb_value.clear();
			for (int i = 1; i < g_cli_argc; i++)
			{
				if (g_cli_argv[i] &&
				    strncmp(g_cli_argv[i], "/usb:", 5) == 0)
				{
					g_saved_usb_value = g_cli_argv[i] + 5;
					break;
				}
			}
			if (g_saved_usb_value.empty())
				g_saved_usb_value = "device:*";
		}

		// 保存 /drive: 参数用于重连时恢复
		g_saved_drive_args.clear();
		for (int i = 1; i < g_cli_argc; i++)
		{
			if (g_cli_argv[i] &&
			    strncmp(g_cli_argv[i], "/drive:", 7) == 0)
			{
				g_saved_drive_args.push_back(g_cli_argv[i] + 7);
			}
		}

		// FreeRDP 的 CLI 解析器处理 /clipboard:direction-to:* 和 /clipboard:files-to:*
		// 等子选项时，只会更新 FreeRDP_ClipboardFeatureMask，但不会设置
		// FreeRDP_RedirectClipboard = TRUE。若此处不补救，cliprdr 通道将不会加载。
		if (!freerdp_settings_get_bool(settings, FreeRDP_RedirectClipboard))
		{
			for (int i = 1; i < g_cli_argc; i++)
			{
				if (g_cli_argv[i] &&
				    strncmp(g_cli_argv[i], "/clipboard:", 11) == 0)
				{
					freerdp_settings_set_bool(
					    settings, FreeRDP_RedirectClipboard, TRUE);
					qf::log::info("rdp/pre-connect",
					              "clipboard re-enabled for /clipboard: sub-option");
					break;
				}
			}
		}
	}

	// 磁盘重定向 — 从保存的 CLI 参数恢复（首次连接或重连均执行）
	// 首次连接时 CLI 解析已添加 drive，此处跳过；重连时 collection 已被 free，需要恢复。
	if (!g_saved_drive_args.empty() &&
	    !freerdp_device_collection_find_type(settings, RDPDR_DTYP_FILESYSTEM))
	{
		for (const auto& arg : g_saved_drive_args)
		{
			// arg 格式为 "NAME,/path"，分割 name 和 path
			auto comma = arg.find(',');
			if (comma == std::string::npos || comma == 0 || comma == arg.size() - 1)
			{
				qf::log::warn("rdp/pre-connect",
				              "invalid saved drive arg: {}", arg);
				continue;
			}
			std::string name = arg.substr(0, comma);
			std::string path = arg.substr(comma + 1);
			const char* args[] = {"drive", name.c_str(), path.c_str(), nullptr};
			if (!freerdp_client_add_device_channel(settings, 3, args))
				qf::log::error("rdp/pre-connect",
				               "restore drive {} -> {} failed", name, path);
			else
				qf::log::info("rdp/pre-connect",
				              "restored drive {} -> {}", name, path);
		}
	}

	// 分辨率：瘦客户机固定全屏，会话分辨率一次性下发——取 QML Item 的物理尺寸
	// （逻辑尺寸 × devicePixelRatio），此后不再随窗口尺寸变化调整。
	{
		uint32_t actualW = 0;
		uint32_t actualH = 0;
		if (auto* win = g_rdpViewItem->window())
		{
			actualW = static_cast<uint32_t>(std::round(
			    g_rdpViewItem->width() * win->devicePixelRatio()));
			actualH = static_cast<uint32_t>(std::round(
			    g_rdpViewItem->height() * win->devicePixelRatio()));
			qf::log::warn("rdp/pre-connect",
			    ">>> pre-connect: item={}x{} dpr={} phys={}x{} <<<",
			    g_rdpViewItem->width(), g_rdpViewItem->height(),
			    win->devicePixelRatio(), actualW, actualH);
		}
		if (actualW == 0 || actualH == 0)
		{
			actualW = g_client->view_width_;
			actualH = g_client->view_height_;
		}
		if (actualW == 0 || actualH == 0)
		{
			actualW = 1024;
			actualH = 768;
		}
		/* 对齐到 4 的倍数，避免服务器 round 请求尺寸导致 1-2px 黑边/拉伸 */
		actualW = (actualW + 3) & ~3u;
		actualH = (actualH + 3) & ~3u;
		qf::log::warn("rdp/display", ">>> Sending DesktopWidth={} DesktopHeight={} to RDP server <<<", actualW, actualH);
		freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, actualW);
		freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, actualH);


		/* Set monitor layout so the server uses our resolution during GFX init */
		{
			rdpMonitor monitors[1] = {};
			monitors[0].x          = 0;
			monitors[0].y          = 0;
			monitors[0].width      = static_cast<INT32>(actualW);
			monitors[0].height     = static_cast<INT32>(actualH);
			monitors[0].is_primary = TRUE;
			monitors[0].attributes.orientation        = ORIENTATION_LANDSCAPE;
			monitors[0].attributes.desktopScaleFactor  = 100;
			monitors[0].attributes.deviceScaleFactor   = 100;
			freerdp_settings_set_monitor_def_array_sorted(settings, monitors, 1);
			qf::log::warn("rdp/display",
			    ">>> Set monitor layout: {}x{} is_primary=1 <<<",
			    monitors[0].width, monitors[0].height);
		}
	}
	freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32);

	// 跳过证书强校验（测试自签名证书时非常实用）
	freerdp_settings_set_bool(settings, FreeRDP_IgnoreCertificate, TRUE);

	// 允许本地图形解码。
	freerdp_settings_set_bool(settings, FreeRDP_DeactivateClientDecoding, FALSE);

	// 启用标准 RDP 压缩。带宽节省约 30%，无视觉质量损失（无损）。
	freerdp_settings_set_bool(settings, FreeRDP_CompressionEnabled, TRUE);

	freerdp_settings_set_bool(settings, FreeRDP_NetworkAutoDetect, TRUE);
	freerdp_settings_set_bool(settings, FreeRDP_SupportHeartbeatPdu, FALSE);
	freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransport, TRUE);

	// TCP 连接超时 5 秒：兼顾短线重连快速判定和 ARP 解析时间
	freerdp_settings_set_uint32(settings, FreeRDP_TcpConnectTimeout, 5);
	qf::log::info("rdp/debug", "TcpConnectTimeout={} SupportMultitransport={}",
	              freerdp_settings_get_uint32(settings, FreeRDP_TcpConnectTimeout),
	              freerdp_settings_get_bool(settings, FreeRDP_SupportMultitransport));

	// Clipboard redirection — controlled by CLI /clipboard or .rdp redirectclipboard.
	// When not specified, clipboard is disabled by default.
	//   /clipboard                        → enable all (text+image+file, both directions)
	//   /clipboard:direction-to:remote    → local-to-remote only
	//   /clipboard:direction-to:local     → remote-to-local only
	//   /clipboard:direction-to:off       → disable text/image
	//   /clipboard:files-to:off           → disable file transfer
	//   /clipboard:on / /clipboard:off    → toggle

	// Drive Redirection — CLI 参数（/drive:name,path）或 .rdp 文件显式配置，
	// 默认禁用。
	// 此处只需确保 DeviceRedirection 开启（否则 rdpdr 不会加载）。
	freerdp_settings_set_bool(settings, FreeRDP_DeviceRedirection, TRUE);

	// USB Redirection — 仅当 CLI（/usb:）或 .rdp 文件（usbdevicestoredirect）
	// 显式启用 USB 重定向后，工具栏选择的设备才会被添加。
	if (g_usb_cli_enabled)
	{
		if (!g_usbManager)
		{
			qf::log::debug("rdp/pre-connect",
			               "USB CLI enabled but no USB manager");
		}
		else
		{
			auto selected = g_usbManager->selectedDevices();
			if (!selected.empty())
			{
				qf::log::info("rdp/pre-connect",
				              "toolbar has {} device(s) selected, adding via toolbar",
				              selected.size());

				/* urbdrc 语法：/usb:[dbg,][id:<vid>:<pid>#...,][addr:<bus>:<addr>#...,][auto]
				 * 两条硬约束：
				 *  1) id: 与 addr: 二选一 —— udevman 先看 devices_vid_pid，命中即 return，
				 *     因此同一 VID:PID 出现多支时只能整次连接改用 addr:；
				 *  2) 多设备必须写进同一条参数、用 '#' 分隔 —— 解析时对两个集合都是直接赋值，
				 *     写多条同类参数只会保留最后一条。 */
				const bool byAddr = g_usbManager->selectionNeedsAddr();
				if (byAddr)
					qf::log::warn("rdp/pre-connect",
					              "duplicate VID:PID in selection, switching to addr: mode");

				std::string value = byAddr ? "addr:" : "id:";
				for (size_t i = 0; i < selected.size(); i++)
				{
					char item[32];
					if (byAddr)
						snprintf(item, sizeof(item), "%02x:%02x", selected[i].bus,
						         selected[i].addr);
					else
						snprintf(item, sizeof(item), "%04x:%04x", selected[i].vid,
						         selected[i].pid);
					if (i > 0)
						value += '#';
					value += item;
				}

				/* freerdp_client_add_dynamic_channel() 对已存在的通道直接返回 TRUE
				 * 且不追加任何参数，而这里要改的正是 CLI/.rdp 已注册的 urbdrc 通道，
				 * 因此必须先删掉再重新添加，否则勾选不会生效。 */
				freerdp_client_del_dynamic_channel(settings, URBDRC_CHANNEL_NAME);
				const char* usb_args[] = {URBDRC_CHANNEL_NAME, value.c_str(), nullptr};
				if (!freerdp_client_add_dynamic_channel(settings, 2, usb_args))
					qf::log::warn("rdp/pre-connect", "USB redirect failed for {}", value);
				else
					qf::log::info("rdp/pre-connect", "USB redirect enabled for {}", value);
			}
			else
			{
				// 没有工具栏选择 — 检查 urbdrc 是否已在 collection 中
				// （初始连接时 CLI 解析已添加，无需重复添加）
				ADDIN_ARGV* existing =
				    freerdp_dynamic_channel_collection_find(settings, URBDRC_CHANNEL_NAME);
				if (!existing && !g_saved_usb_value.empty())
				{
					qf::log::info("rdp/pre-connect",
					              "restoring USB redirect from saved value: {}",
					              g_saved_usb_value);
					size_t count = 0;
					char** ptr = CommandLineParseCommaSeparatedValuesEx(
					    URBDRC_CHANNEL_NAME, g_saved_usb_value.c_str(), &count);
					if (ptr)
					{
						freerdp_client_add_dynamic_channel(settings, count,
						                                   (const char* const*)ptr);
						CommandLineParserFree(ptr);
					}
				}
				else if (!existing)
				{
					qf::log::debug("rdp/pre-connect",
					               "USB CLI enabled but no saved value to restore");
				}
			}
		}
	}
	else
	{
		qf::log::debug("rdp/pre-connect",
		               "USB redirect not enabled via CLI/.rdp, skip toolbar selection");
	}

	// 摄像头重定向（rdpecam）— 默认重定向所有摄像头设备
	{
		const char* camera_args[] = {RDPECAM_DVC_CHANNEL_NAME, "device:*", nullptr};
		if (!freerdp_client_add_dynamic_channel(settings, 2, camera_args))
			qf::log::warn("rdp/pre-connect", "camera redirect failed");
		else
			qf::log::info("rdp/pre-connect", "camera redirect enabled (all devices)");
	}

		// 麦克风重定向（audin）— 使用 PulseAudio 后端捕捉本地麦克风输入
		{
			const char* mic_args[] = {AUDIN_CHANNEL_NAME, "sys:pulse", nullptr};
			if (!freerdp_client_add_dynamic_channel(settings, 2, mic_args))
					qf::log::warn("rdp/pre-connect", "microphone redirect failed");
			else
					qf::log::info("rdp/pre-connect", "microphone redirect enabled (PulseAudio)");
		}
	freerdp_settings_set_bool(settings, FreeRDP_AudioCapture, TRUE);


	// GFX 图形管道 — 服务端使用压缩编解码（RemoteFX/Progressive/AVC）传送图像帧，
	// 相比裸 GDI 绘图指令大幅降低带宽消耗，视频播放更流畅
	freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE);
	// 瘦客户端模式：减小客户端缓存大小，适合软件渲染
	freerdp_settings_set_bool(settings, FreeRDP_GfxThinClient, TRUE);
	// 仅在未传命令行参数时套用默认的 H.264 编解码开关；
	// 传了 CLI 参数（如 /gfx:avc420）则由 FreeRDP 命令行解析结果决定，不再覆盖。
	if (g_cli_argc <= 1)
	{
		freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE);
		freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, TRUE);
		freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, TRUE);
	}
	// 帧标记启用后服务端按帧为单位发送更新，配合 FrameAcknowledge 做流控
	freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled, TRUE);
	// 帧确认阈值：服务端最多堆积 2 帧未确认时继续发送，平衡流畅度和延迟
	freerdp_settings_set_uint32(settings, FreeRDP_FrameAcknowledge, 2);
	// 字体平滑：启用 ClearType 字体平滑，文字边缘更清晰
	freerdp_settings_set_bool(settings, FreeRDP_AllowFontSmoothing, TRUE);

	PubSub_SubscribeChannelConnected(instance->context->pubSub, qf_channel_connected_callback);
	PubSub_SubscribeChannelDisconnected(instance->context->pubSub,
	                                    qf_channel_disconnected_callback);

	qf::log::info("rdp/pre-connect", "configuration applied");
	return TRUE;
}

/* =====================================================================
 * 磁盘重定向 / USB 透传 的互斥状态
 *
 * 只要本次连接启用了磁盘重定向，落在自动挂载点下的存储卷就会被 rdpdr 以
 * 盘符形式直接送进虚拟机（FreeRDP 官方机制），这些设备不应再重复走 USB 透传。
 * 这里把重定向状态同步给 USBManager，供其列表置灰与挂载点标注。
 * ===================================================================== */
static void updateDriveRedirectState(rdpSettings* settings)
{
	if (!settings || !g_usbManager)
		return;

	bool wildcard = false;
	QStringList paths;

	/* drivestoredirect:s:* 等形式的原始值不会被 FreeRDP 清空，可直接读取 */
	const char* drivesToRedirect =
	    freerdp_settings_get_string(settings, FreeRDP_DrivesToRedirect);
	if (drivesToRedirect && *drivesToRedirect)
	{
		std::string value(drivesToRedirect);
		size_t pos = 0;
		while (pos <= value.size())
		{
			const size_t next = value.find(';', pos);
			std::string tok = value.substr(
			    pos, (next == std::string::npos) ? std::string::npos : next - pos);
			pos = (next == std::string::npos) ? value.size() + 1 : next + 1;

			if (tok.find('*') != std::string::npos)
			{
				wildcard = true;
				break;
			}

			/* <label>(<path>) 或 <path>(<label>)：取出其中的路径部分 */
			const size_t open = tok.find('(');
			if (open != std::string::npos)
			{
				const size_t close = tok.find(')', open);
				if (close != std::string::npos && close > open + 1)
					tok = tok.substr(open + 1, close - open - 1);
			}
			if (!tok.empty() && tok[0] == '/')
				paths << QString::fromStdString(tok);
		}
	}

	/* 设备表是最终事实：/drives 通配设备（Path == "*"）、/drive:NAME,path、
	 * drivestoredirect 解析结果都会体现在这里 */
	const UINT32 count = freerdp_settings_get_uint32(settings, FreeRDP_DeviceCount);
	for (UINT32 i = 0; i < count; i++)
	{
		const RDPDR_DEVICE* device = static_cast<const RDPDR_DEVICE*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_DeviceArray, i));
		if (!device || (device->Type != RDPDR_DTYP_FILESYSTEM))
			continue;

		const RDPDR_DRIVE* drive = reinterpret_cast<const RDPDR_DRIVE*>(device);
		if (!drive->Path)
			continue;

		if (strcmp(drive->Path, "*") == 0)
		{
			wildcard = true;
			break;
		}
		/* "%" 为用户主目录，非路径字面量 */
		if (strcmp(drive->Path, "%") == 0 || drive->Path[0] != '/')
			continue;
		paths << QString::fromStdString(drive->Path);
	}

	g_usbManager->setDiskRedirectState(wildcard, paths);
	qf::log::info("rdp/post-connect", "disk redirect state: wildcard={} explicit_paths={}",
	              wildcard, paths.size());
}

static BOOL my_post_connect(freerdp* instance)
{
	rdpUpdate* update = instance->context->update;

	/*
	 * Without these callbacks, the first bitmap/palette update can be treated
	 * as unhandled and the main loop exits immediately. For a headless test
	 * client we intentionally consume them without rendering.
	 */
	update->BeginPaint = noop_begin_paint;
	update->EndPaint = noop_end_paint;
	update->DesktopResize = noop_desktop_resize;
	// update->BitmapUpdate = noop_bitmap_update;
	update->Palette = noop_palette_update;
	update->PlaySound = noop_play_sound;
	update->SetKeyboardIndicators = noop_keyboard_set_indicators;
	update->SetKeyboardImeStatus = noop_keyboard_set_ime_status;

	if (!gdi_init(instance, PIXEL_FORMAT_BGRX32))
	{
		qf::log::error("rdp/post-connect", "gdi_init failed");
		return FALSE;
	}

		/* Keep FreeRDP's default GDI buffer (heap-allocated by gdi_init).
		 * No DMA-BUF -- frame data is copied to a staging buffer in
		 * updateGdiFrame() and uploaded to GL texture on the render thread.
		 */
		{
			rdpGdi* gdi = instance->context->gdi;
			const uint32_t w = freerdp_settings_get_uint32(
			    instance->context->settings, FreeRDP_DesktopWidth);
			const uint32_t h = freerdp_settings_get_uint32(
			    instance->context->settings, FreeRDP_DesktopHeight);
			/* Resize staging buffer synchronously on RDP thread. */
			g_rdpViewItem->resizeStagingBuffer(w, h);
			/* Dispatch GUI-thread-only work via invokeMethod. */
			QMetaObject::invokeMethod(g_rdpViewItem, [=]() {
				g_rdpViewItem->notifyFrameResized();
			}, Qt::QueuedConnection);
		}
	/* Register RDP pointer (cursor) callbacks so the server's cursor shape
	 * updates are rendered locally. Without this, the Qt arrow cursor stays
	 * visible permanently — the server can't hide it (SYSPTR_NULL) nor change
	 * its appearance. */
	{
		rdpPointer pointer;
		memset(&pointer, 0, sizeof(pointer));
		pointer.size        = sizeof(pointer);
		pointer.New         = my_pointer_new;
		pointer.Free        = my_pointer_free;
		pointer.Set         = my_pointer_set;
		pointer.SetNull     = my_pointer_setnull;
		pointer.SetDefault  = my_pointer_setdefault;
		pointer.SetPosition = my_pointer_setposition;
		graphics_register_pointer(instance->context->graphics, &pointer);
		qf::log::info("rdp/pointer", "pointer callbacks registered");
	}

	g_rdpViewItem->setFreeRDP_context(instance->context);

	/* 此时 freerdp_client_load_addins() 已经执行（freerdp_connect_begin →
	 * utils_reload_channels → LoadChannels），设备表里能看到本次连接最终生效的
	 * 磁盘重定向配置，据此同步给 USB 列表做置灰与标注。 */
	updateDriveRedirectState(instance->context->settings);

	/* 瘦客户机专用：会话分辨率已由 pre_connect() 按全屏尺寸一次性下发，
	 * 不再需要连接后通过 Disp DVC 校正初始分辨率。 */

	return TRUE;
}

void rdp_loop_thread()
{
	DWORD rc = 1;

	qf::log::info("rdp/session", "starting FreeRDP loop");

	// Register FreeRDP's built-in static addin provider, then wrap it
	// with our custom provider that also knows about built-in pulse backend
	freerdp_register_addin_provider(freerdp_channels_load_static_addin_entry, 0);
	g_orig_addin_provider = freerdp_get_current_addin_provider();
	freerdp_register_addin_provider(qf_addin_provider, 0);
	g_instance = freerdp_new();
	if (!g_instance)
	{
		qf::log::error("rdp/session", "failed to allocate FreeRDP instance");
		return;
	}

	// 3. 注册回调
	g_instance->PreConnect = my_pre_connect;
	g_instance->PostConnect = my_post_connect;
	g_instance->LoadChannels = my_load_channels;

	// 4. 创建 RDP 上下文，它会根据 instance 自动分配 settings 内存
	if (!freerdp_context_new(g_instance))
	{
		qf::log::error("rdp/session", "failed to allocate RDP context");
		goto fail;
	}

	// 5. 尝试连接（瞬态失败自动重试 3 次）
	// CLI 参数解析和默认 drive 回退移到 my_pre_connect() 中执行，
	// 确保在 freerdp_device_collection_free() 清理之后才添加设备。
	qf::log::info("rdp/connect", "attempting to connect");

	{
		BOOL connected = FALSE;
		int attempt = 0;
		while (!connected && attempt < 3 && !g_stopped)
		{
			if (attempt > 0)
			{
				int delay = 500;
				qf::log::info("rdp/connect", "retry attempt {}/3 after {}ms",
				              attempt + 1, delay);
				Sleep(delay);
			}
			attempt++;
			connected = freerdp_connect(g_instance);
			if (connected)
			{
				qf::log::info("rdp/connect", "connected successfully");
				break;
			}
			DWORD freerdp_err = freerdp_get_last_error(g_instance->context);
			qf::log::error("rdp/connect", "connection failed: freerdp_error=0x{:08X} errno={} [{}]",
			               freerdp_err, errno, strerror(errno));
		}

		if (!connected)
		{
			/* Notify QML to close the window since connection failed. */
			if (g_rdpViewItem)
			{
				QMetaObject::invokeMethod(g_rdpViewItem, "notifyDisconnected",
				                          Qt::QueuedConnection);
			}
		}
	}

	if (!freerdp_shall_disconnect_context(g_instance->context) && !g_stopped)
	{
		enum { STATE_CONNECTED, STATE_RECONNECTING, STATE_DISCONNECTED } state = STATE_CONNECTED;
		DWORD nCount = 0;
		DWORD status = 0;
		HANDLE handles[MAXIMUM_WAIT_OBJECTS] = {};

		while (state != STATE_DISCONNECTED && !g_stopped)
		{
			switch (state)
			{
				case STATE_CONNECTED:
				{
					nCount = freerdp_get_event_handles(g_instance->context, handles,
					                                   ARRAYSIZE(handles));

					if (nCount == 0)
					{
						state = STATE_RECONNECTING;
						break;
					}

					status = WaitForMultipleObjects(nCount, handles, FALSE, 100);

					if (status == WAIT_FAILED)
					{
						state = STATE_RECONNECTING;
						break;
					}

					// Check reconnect request before processing events
					if (g_reconnectRequested.exchange(false))
					{
						qf::log::info("rdp/reconnect",
						              "USB device changed, reconnecting...");
						state = STATE_RECONNECTING;
						break;
					}

					if (status == WAIT_TIMEOUT)
						{ break; }

					/* Wait for GPU to finish reading DMA-BUF before
					 * FreeRDP writes new frame data into it.
					 * This runs on the FreeRDP thread so the Qt GUI
					 * thread is never blocked by the fence. */
					if (g_rdpViewItem)

					if (!freerdp_check_event_handles(g_instance->context))
					{
						state = STATE_RECONNECTING;
						break;
					}

					if (freerdp_shall_disconnect_context(g_instance->context))
						state = STATE_DISCONNECTED;
					break;
				}

				case STATE_RECONNECTING:
				{
					BOOL connected = FALSE;

					for (int attempt = 0; attempt < 3 && !g_stopped; attempt++)
					{
						freerdp_disconnect(g_instance);

						/* freerdp_disconnect frees all channel contexts —
						 * clear raw pointers so no callback uses
						 * dangling pointers. */
						g_dispContext = nullptr;
						g_gfxContext = nullptr;
						g_clipboard_client_context = nullptr;
						g_client->cliprdr_client_context_ = nullptr;

						if (freerdp_connect(g_instance))
						{
							connected = TRUE;
							break;
						}

						for (int i = 0; i < 5 && !g_stopped; i++)
							Sleep(100);
					}

					state = connected ? STATE_CONNECTED : STATE_DISCONNECTED;
					break;
				}

				case STATE_DISCONNECTED:
					break;
			}
		}

		rc = freerdp_get_last_error(g_instance->context);

		qf::log::info("rdp/disconnect", "disconnecting");
		freerdp_disconnect(g_instance);

		/* Clear USB device selection (session ended). */
		if (g_usbManager)
			g_usbManager->clearSelection();

		/* Notify QML that the remote connection was lost.
		 * Runs on the FreeRDP thread — invokeMethod queues it to the main thread. */
		if (g_rdpViewItem)
		{
			QMetaObject::invokeMethod(g_rdpViewItem, "notifyDisconnected",
			                          Qt::QueuedConnection);
		}
	}

fail:
	qf::log::info("rdp/session", "test finished");
	freerdp_context_free(g_instance);
	freerdp_free(g_instance);

	qf::log::info("rdp/session", "FreeRDP instance freed rc={}", rc);
}

void stop()
{
	g_stopped = true; // 设置停止标志
	if (g_freerdp_thread)
	{
		g_freerdp_thread->join(); // 等待子线程结束
		g_freerdp_thread.reset(); // 清理线程指针
	}
}

/* Called from QML (RdpViewItem::startConnection) after the window has been
 * shown and maximized.  Reads the actual item size and starts the RDP thread
 * with the correct resolution from the outset. */

/* 瘦客户机专用：窗口固定全屏，动态分辨率调整（notify_window_resized /
 * disp SendMonitorLayout / debounce timer）已整体移除。 */

void start_rdp_connection()
{
	if (!g_rdpViewItem || !g_client)
		return;

	/*
	 * 注意：光标对象一律在 GUI 线程按需创建（my_pointer_set /
	 * my_pointer_setnull 的排队回调里），这里不再预创建，避免在
	 * QGuiApplication 就绪前或 RDP 线程里构造 QCursor 导致
	 * QCursor::shape() 解引用空指针。
	 *
	 * Defer the resolution computation by 50ms so the window is fully
	 * laid out and the compositor has set the correct DPR.  At
	 * Component.onCompleted + Qt.callLater time, the QML Item width
	 * and window DPR are both unreliable.  After 50ms they settle.
	 *
	 * The RDP thread needs ~50-100ms for network negotiation before
	 * calling pre_connect(), so this timer always fires in time.
	 */
	g_client->view_width_  = 1024;
	g_client->view_height_ = 768;
	QTimer::singleShot(50, []()
	{
		if (auto* win = g_rdpViewItem->window())
		{
			uint32_t w = static_cast<uint32_t>(std::round(
			    g_rdpViewItem->width() * win->devicePixelRatio()));
			uint32_t h = static_cast<uint32_t>(std::round(
			    g_rdpViewItem->height() * win->devicePixelRatio()));
			qf::log::warn("rdp/start",
			    ">>> deferred (50ms) item={}x{} dpr={} phys={}x{} <<<",
			    g_rdpViewItem->width(), g_rdpViewItem->height(),
			    win->devicePixelRatio(), w, h);
			if (w >= 640 && h >= 480)
			{
				g_client->view_width_  = w;
				g_client->view_height_ = h;
			}
		}
		qf::log::warn("rdp/start",
		    ">>> starting connection with window size {}x{}",
		    g_client->view_width_, g_client->view_height_);
		g_freerdp_thread = std::make_unique<std::thread>(rdp_loop_thread);
	});
}

int main(int argc, char* argv[])
{
	// Store command-line arguments for later use in rdp_loop_thread
	g_cli_argc = argc;
	g_cli_argv = argv;

	// Suppress FreeRDP WLog INFO/DEBUG, keep WARN and above only
	WLog_SetLogLevel(WLog_GetRoot(), WLOG_WARN);

	qf::log::init();
	/* 设置 Wayland app_id（Qt 会去掉 .desktop 后缀）。GNOME 按 app_id 匹配已安装的
	 * qf-client.desktop，并据此记录"允许抑制快捷键"的授权，名字必须与随包安装的一致。 */
	QGuiApplication::setDesktopFileName(QStringLiteral("qf-client"));
	QGuiApplication app(argc, argv);
	QQmlApplicationEngine engine;

	// Create USBManager and expose to QML
	g_usbManager = std::make_unique<USBManager>();
	engine.rootContext()->setContextProperty("usbManager", g_usbManager.get());

	// When USB selection is applied, trigger a reconnect so the urbdrc
	// channel gets registered with the new device IDs.
	QObject::connect(g_usbManager.get(), &USBManager::reconnectRequested, []() {
		g_reconnectRequested = true;
	});

	// Qt 6 会将打包的 QML 映射到 qrc:/URI名/文件名
	const QUrl url(QStringLiteral("qrc:/MyTestApp/main.qml"));

	QObject::connect(
	    &engine, &QQmlApplicationEngine::objectCreated, &app,
	    [url](QObject* obj, const QUrl& objUrl)
	    {
		    if (!obj && url == objUrl)
		    {
			    QCoreApplication::exit(-1);
		    }
	    },
	    Qt::QueuedConnection);

	engine.load(url);

	if (engine.rootObjects().isEmpty())
	{
		qWarning("Failed to load QML file.");
		stop();
		return -1;
	}

	QObject* root = engine.rootObjects().first();
	g_rdpViewItem = root->findChild<RdpViewItem*>("rdpViewItem");
	if (!g_rdpViewItem)
	{
		qWarning("Failed to find RdpViewItem in QML.");
		stop();
		return -1;
	}

	g_client = std::make_shared<qf::client_t>();
	g_rdpViewItem->set_qfclient_context(g_client);
	g_client->rdpViewItem = g_rdpViewItem;

	/* dma_buf 零拷贝：先注册回调。真正的开关由渲染线程在探测到 EGL 支持
	 * dma_buf 导入后才打开，在那之前所有帧都走原有 CPU 回读路径。 */
	g_rdpViewItem->registerDmaBufCallback();

	/* RDP thread NOT started here — it will be triggered by QML's Timer
	 * after the window has been shown and maximized, so that the correct
	 * content-area resolution is known upfront. */

	int rt = app.exec();

	stop();

	return rt;
}
