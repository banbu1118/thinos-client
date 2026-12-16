#pragma once

#include <QObject>
#include <QQuickItem>
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QSGRenderNode>
#include <QOpenGLContext>
#include <QQuickWindow>
#include <QRunnable>
#include <QMutex>
#include <QtQml/qqmlregistration.h>
#include <qeventloop.h>
#include <qnamespace.h>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QClipboard>
#include <QMimeData>
#include <QByteArray>
#include <QtEndian>
#include <QFileInfo>
#include <QDir>
#include <winpr/user.h>

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <libdrm/drm_fourcc.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

/* Forward declaration — implemented in mini-qf-client.cc.
 * Called on every local mouse move. Restores the last non-null RDP cursor
 * if the server hid it via SYSPTR_NULL.  Only restores when the pointer
 * has moved at least CURSOR_RESTORE_THRESHOLD pixels from the hide
 * position, so that tiny sensor noise doesn't defeat auto-hide. */
extern void rdp_notify_mouse_moved(double qx, double qy);

#include "freerdp/freerdp.h"
#include "freerdp/client/cliprdr.h"
#include "freerdp/input.h"
#include "freerdp/codec/h264.h"

#include "qf_util.h"
#include "qf_log.h"
#include "kbd-shortcuts-inhibit.h"

/* Forward declarations from mini-qf-client.cc */
void start_rdp_connection();

/* =========================================================================
 * RenderNode — QSGRenderNode subclass for GL texture rendering
 *
 * The render() method runs INSIDE the scene graph's render pass, so native
 * GL commands are valid (unlike beforeRendering/afterRendering signals which
 * fire outside the render pass in Qt 6.8 QRhi).
 *
 * Frame data is uploaded to the texture on the render thread via
 * beforeRendering signal; this node only draws the textured quad.
 * ========================================================================= */
class RenderNode : public QSGRenderNode
{
public:
    /* These are pointers to RdpViewItem's atomics, set/reset atomically */
    std::atomic<GLuint>* glTexture = nullptr;
    std::atomic<GLuint>* program   = nullptr;
    std::atomic<GLuint>* vbo       = nullptr;

    /* dma_buf 零拷贝路径：renderPath 为 1 时改用 external 纹理与对应着色器 */
    std::atomic<int>*    renderPath = nullptr;
    std::atomic<GLuint>* extTexture = nullptr;
    std::atomic<GLuint>* extProgram = nullptr;

    /* AVC444 GPU 合成路径（renderPath == 2）：四张 R8 纹理
     * [role][plane]，role 0=主流 1=辅助流，plane 0=Y 1=UV（NV12 交织，按字节采样） */
    std::atomic<GLuint>*  avc444Program  = nullptr;
    std::atomic<GLuint>*  avc444Plane[2][2] = { { nullptr, nullptr }, { nullptr, nullptr } };
    std::atomic<uint32_t>* avc444AlignedWidth = nullptr;
    /* 桌面尺寸（设备无关像素即像素数）：着色器用它把 [0,1] 的纹理坐标换算成画面像素坐标 */
    uint32_t              avc444DesktopW = 0;
    uint32_t              avc444DesktopH = 0;

    /* Explicit viewport size — set by updatePaintNode from boundingRect.
     * RenderNode renders with these dimensions via glViewport()
     * instead of relying on the scene graph's cached viewport, which may
     * lag behind QML layout changes (see the "stuck resize" bug). */
    int vpW = 0;
    int vpH = 0;

    StateFlags changedStates() const override
    {
        /* We don't modify scene graph state that needs restoring */
        return {};
    }

    void render(const RenderState*) override
    {
        if (!glTexture || !program || !vbo)
        {
            qf::log::info("render/node", "early-return: null ptr");
            return;
        }

        GLuint tex = glTexture->load(std::memory_order_acquire);
        GLuint prog = program->load(std::memory_order_acquire);
        GLuint buf = vbo->load(std::memory_order_acquire);
        if (!tex || !prog || !buf)
        {
            qf::log::info("render/node",
                "skip render: tex={} prog={} buf={}",
                tex, prog, buf);
            return;
        }

        const int path = renderPath ? renderPath->load(std::memory_order_acquire) : 0;

        /* AVC444 GPU 合成：四张 R8 纹理（主流/辅助流 × Y/UV）在着色器里重排成
         * 4:4:4 并转 RGB，代替 FreeRDP 侧的回读 + CPU 合成。纹理还没就绪时返回
         * false，退到下面的 CPU 纹理路径，避免整块变黑。 */
        if (path == 2 && avc444Program && avc444AlignedWidth)
        {
            const GLuint aprog = avc444Program->load(std::memory_order_acquire);
            if (aprog && drawAvc444(aprog, buf))
                return;
        }

        /* dma_buf 零拷贝帧使用 GL_TEXTURE_EXTERNAL_OES（由驱动做 NV12→RGB） */
        GLenum target = GL_TEXTURE_2D;
        if (path == 1 && extTexture && extProgram)
        {
            const GLuint etex = extTexture->load(std::memory_order_acquire);
            const GLuint eprog = extProgram->load(std::memory_order_acquire);
            if (etex && eprog)
            {
                target = GL_TEXTURE_EXTERNAL_OES;
                tex = etex;
                prog = eprog;
            }
        }

        // 显式设置 GL 视口为 QML item 的实际大小，
        // 不依赖场景图的缓存视口（缩放后场景图可能仍用旧尺寸）。
        if (vpW > 0 && vpH > 0)
            glViewport(0, 0, vpW, vpH);

        glUseProgram(prog);
        bindQuadAttributes(prog, buf);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(target, tex);
        const GLint texUniform = glGetUniformLocation(prog, "uTexture");
        if (texUniform >= 0)
            glUniform1i(texUniform, 0);

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glActiveTexture(GL_TEXTURE0);
        glUseProgram(0);
    }

private:
    /* 顶点缓冲里 pos(2) + tex(2)，两条渲染路径共用 */
    void bindQuadAttributes(GLuint prog, GLuint buf) const
    {
        const GLint posAttr = glGetAttribLocation(prog, "aPos");
        const GLint tcAttr  = glGetAttribLocation(prog, "aTexCoord");

        glBindBuffer(GL_ARRAY_BUFFER, buf);
        constexpr GLsizei stride = 4 * sizeof(float);

        if (posAttr >= 0)
        {
            glEnableVertexAttribArray(static_cast<GLuint>(posAttr));
            glVertexAttribPointer(static_cast<GLuint>(posAttr), 2, GL_FLOAT,
                                  GL_FALSE, stride, nullptr);
        }
        if (tcAttr >= 0)
        {
            glEnableVertexAttribArray(static_cast<GLuint>(tcAttr));
            glVertexAttribPointer(static_cast<GLuint>(tcAttr), 2, GL_FLOAT,
                                  GL_FALSE, stride,
                                  reinterpret_cast<const void*>(2 * sizeof(float)));
        }
    }

    void unbindQuadAttributes(GLuint prog) const
    {
        const GLint posAttr = glGetAttribLocation(prog, "aPos");
        const GLint tcAttr  = glGetAttribLocation(prog, "aTexCoord");
        if (posAttr >= 0)
            glDisableVertexAttribArray(static_cast<GLuint>(posAttr));
        if (tcAttr >= 0)
            glDisableVertexAttribArray(static_cast<GLuint>(tcAttr));
    }

    /* AVC444 合成：uLumaY/uLumaUV 是主流的两张 R8（Y 平面 / NV12 交织 UV 平面），
     * uAuxY/uAuxUV 是辅助流的同样两张。坐标由 vTexCoord 归一化后换算，这样
     * item 被缩放时依然按画面像素寻址。
     *
     * 主流两张就足够画出一张完整的 4:2:0 画面（服务端发 op=1 时只有主流），
     * 所以只有主流时也走这条路，由 uUseAux 告诉着色器别去取辅助流的色度。
     * 辅助流到过之后才需要四张。 */
    bool drawAvc444(GLuint prog, GLuint buf)
    {
        GLuint t[2][2] = { { 0, 0 }, { 0, 0 } };
        for (int pl = 0; pl < 2; pl++)
        {
            if (!avc444Plane[0][pl])
                return false;
            t[0][pl] = avc444Plane[0][pl]->load(std::memory_order_acquire);
            if (!t[0][pl])
                return false;
        }

        bool useAux = (avc444Plane[1][0] != nullptr) && (avc444Plane[1][1] != nullptr);
        for (int pl = 0; useAux && (pl < 2); pl++)
        {
            t[1][pl] = avc444Plane[1][pl]->load(std::memory_order_acquire);
            if (!t[1][pl])
                useAux = false;
        }
        if (!useAux)
        {
            /* 没有辅助流：把辅助流的采样器绑到主流纹理上。分支不会执行，
             * 但可以避免采样器指向不完整纹理带来的驱动差异。 */
            t[1][0] = t[0][0];
            t[1][1] = t[0][1];
        }

        if (vpW > 0 && vpH > 0)
            glViewport(0, 0, vpW, vpH);

        glUseProgram(prog);
        bindQuadAttributes(prog, buf);

        static const char* const names[2][2] = { { "uLumaY", "uLumaUV" },
                                                 { "uAuxY", "uAuxUV" } };
        for (int r = 0; r < 2; r++)
        {
            for (int pl = 0; pl < 2; pl++)
            {
                const int unit = r * 2 + pl;
                glActiveTexture(GL_TEXTURE0 + unit);
                glBindTexture(GL_TEXTURE_2D, t[r][pl]);
                const GLint loc = glGetUniformLocation(prog, names[r][pl]);
                if (loc >= 0)
                    glUniform1i(loc, unit);
            }
        }

        const GLint locSize = glGetUniformLocation(prog, "uDesktopSize");
        if (locSize >= 0)
            glUniform2f(locSize, static_cast<float>(avc444DesktopW),
                        static_cast<float>(avc444DesktopH));

        const GLint locAligned = glGetUniformLocation(prog, "uAlignedWidth");
        if (locAligned >= 0)
            glUniform1i(locAligned,
                        static_cast<int>(avc444AlignedWidth->load(std::memory_order_acquire)));

        const GLint locUseAux = glGetUniformLocation(prog, "uUseAux");
        if (locUseAux >= 0)
            glUniform1i(locUseAux, useAux ? 1 : 0);

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        unbindQuadAttributes(prog);
        glActiveTexture(GL_TEXTURE0);
        glUseProgram(0);
        return true;
    }
};

/* =========================================================================
 * RdpViewItem — QQuickItem-backed RDP view using GL texture upload
 *
 * Rendering pipeline:
 *
 *   FreeRDP thread → decodes H.264 frames into gdi->primary_buffer (heap)
 *
 *   Qt main thread (QueuedConnection from EndPaint):
 *     updateGdiFrame() → copies dirty rect from GDI buffer to staging buffer
 *
 *   Qt render thread (beforeRendering signal):
 *     uploadTextureOnRenderThread() → glTexSubImage2D from staging buffer
 *
 *   Qt render thread (QSGRenderNode::render):
 *     Renders fullscreen textured quad inside the scene graph's render pass
 *
 *   updatePaintNode creates a RenderNode owned by the scene graph.
 * ========================================================================= */
class RdpViewItem : public QQuickItem
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int rdpWidth READ rdpWidth NOTIFY rdpGeometryChanged)
    Q_PROPERTY(int rdpHeight READ rdpHeight NOTIFY rdpGeometryChanged)
    Q_PROPERTY(bool fullscreen READ isFullscreen WRITE setFullscreen NOTIFY fullscreenChanged)

public:
    RdpViewItem(QQuickItem* parent = nullptr) : QQuickItem(parent)
    {
        setAcceptedMouseButtons(Qt::AllButtons);
        setAcceptHoverEvents(true);
        setFlag(QQuickItem::ItemIsFocusScope, true);
        setFocus(true);
        setFlag(QQuickItem::ItemHasContents, true);

        /* Install global event filter to intercept ShortcutOverride events
         * when fullscreen, preventing Qt from consuming keys before they
         * reach the RDP session (e.g. Tab, Ctrl+C, direction keys). */
        if (auto* app = QGuiApplication::instance())
            app->installEventFilter(this);

        connect(QGuiApplication::clipboard(), &QClipboard::dataChanged,
                this, &RdpViewItem::dataChangedCallback);

        /* 失去窗口激活（Alt+Tab 切走、最小化）时释放远端修饰键。
         * Wayland 下切走期间的抬起事件收不到，否则远端会一直卡着 Alt/Win。 */
        connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow* w) {
            if (m_windowActiveConn)
                QObject::disconnect(m_windowActiveConn);
            if (w) {
                m_windowActiveConn = connect(w, &QQuickWindow::activeChanged, this, [this] {
                    if (!window() || !window()->isActive()) {
                        releaseAllRemoteModifiers();
                        m_inhibitSuspended = false;   /* 重新获得焦点后恢复抑制 */
                    }
                    updateShortcutInhibit();
                });
            }
            updateShortcutInhibit();
        });

        qf::log::info("view/init", "RdpViewItem created");
    }
    bool isFullscreen() const { return m_fullscreen; }

    void setFullscreen(bool fs)
    {
        if (m_fullscreen != fs)
        {
            m_fullscreen = fs;
            emit fullscreenChanged();
        }
    }

    /* Intercept ShortcutOverride when fullscreen to prevent Qt
     * from consuming shortcut keys before they reach RDP. */
    bool eventFilter(QObject* /*obj*/, QEvent* event) override
    {
        if (event->type() == QEvent::ShortcutOverride && m_fullscreen)
        {
            if (QGuiApplication::modalWindow())
                return false;
            event->accept();
            return true;
        }
        return false;
    }

    /* DEBUG: track geometry changes */
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override
    {
        QQuickItem::geometryChange(newGeometry, oldGeometry);
        if (newGeometry.size() != oldGeometry.size()) {
            qf::log::info("view/geometry", "size {}x{} -> {}x{}",
                          static_cast<int>(oldGeometry.width()),
                          static_cast<int>(oldGeometry.height()),
                          static_cast<int>(newGeometry.width()),
                          static_cast<int>(newGeometry.height()));
        }
    }

    ~RdpViewItem() override
    {
        /* 最后两个 dma_buf fd（主流 + AVC444 辅助流）由本类持有，必须在这里关闭
         * （EGLImage 已经从该 fd 导入了 GEM handle，关闭 fd 不影响其后续使用）。 */
        {
            std::lock_guard<std::mutex> lock(m_dmaBufMutex);
            if (m_dmaBuf.fd >= 0)
            {
                (void)::close(m_dmaBuf.fd);
                m_dmaBuf.fd = -1;
            }
            if (m_dmaBufAux.fd >= 0)
            {
                (void)::close(m_dmaBufAux.fd);
                m_dmaBufAux.fd = -1;
            }
        }

        /* Schedule GL resource cleanup on render thread */
        if (window())
        {
            window()->scheduleRenderJob(
                new GLResourceCleanupJob(m_glTexture, m_program, m_vbo, m_extTexture, m_extProgram,
                                         m_eglImage, m_avc444Program, m_avc444Tex, m_avc444Img),
                QQuickWindow::BeforeSynchronizingStage);
        }
    }

    /* Expose current RDP resolution to QML for poll logging. */
    int rdpWidth() const { return m_rdpWidth; }
    int rdpHeight() const { return m_rdpHeight; }
    void setRdpGeometry(int w, int h)
    {
        if (m_rdpWidth != w || m_rdpHeight != h)
        {
            m_rdpWidth = w;
            m_rdpHeight = h;
            emit rdpGeometryChanged();
        }
    }

    /* Called from QML after layout completes. */
    Q_INVOKABLE void startConnection()
    {
        start_rdp_connection();
    }

    Q_INVOKABLE void notifyWindowResized()
    {
        /* 瘦客户机专用：窗口固定全屏，分辨率由 pre_connect 一次性下发，
         * 不再响应窗口尺寸变化（动态分辨率调整已移除）。 */
    }

    /* Called from FreeRDP thread when the connection drops. */
    Q_INVOKABLE void notifyDisconnected()
    {
        releaseAllRemoteModifiers();
        m_rdpContext = nullptr;
        updateShortcutInhibit();
        m_qfClientContext.reset();
        QCoreApplication::quit();
    }

    void setFreeRDP_context(rdpContext* context)
    {
        m_rdpContext = context;
        /* 由 RDP 线程调用，抑制请求必须回到 GUI 线程执行 */
        QMetaObject::invokeMethod(this, [this] { updateShortcutInhibit(); }, Qt::QueuedConnection);
    }

    void set_qfclient_context(std::shared_ptr<qf::client_t> context)
    {
        m_qfClientContext = context;
    }

    /* =====================================================================
     * Frame buffer management — replaces DMA-BUF with CPU staging buffer
     * ===================================================================== */

    /* Called from RDP thread (noop_desktop_resize / my_post_connect).
     * Synchronously updates staging buffer dimensions so copyFrameData()
     * always sees matching m_frameWidth/Height and gdi->stride.
     * Only touches POD members and std::vector — safe for cross-thread call. */
    void resizeStagingBuffer(uint32_t w, uint32_t h)
    {
        if (w == m_frameWidth && h == m_frameHeight && !m_frameBuffer.empty())
            return;

        m_frameWidth = w;
        m_frameHeight = h;
        m_frameBuffer.resize(static_cast<size_t>(w) * h * 4); // BGRA, 4 Bpp
        
        const size_t size = static_cast<size_t>(w) * h * 4;
        for (size_t i = 3; i < size; i += 4)
            m_frameBuffer[i] = 0xFF;

        m_texInitNeeded.store(true, std::memory_order_release);

        qf::log::info("view/frame", "staging buffer resized to {}x{}", w, h);
    }

    /* Called from GUI thread (via invokeMethod after resizeStagingBuffer).
     * Sets up the beforeRendering connection and triggers a scene graph
     * redraw so the new texture gets created and uploaded. */
    void notifyFrameResized()
    {
        ensureRenderConnected();
        update();
    }

    /* Connect beforeRendering to upload frame data to GL texture.
     * Called once when the first frame buffer is allocated. */
    void ensureRenderConnected()
    {
        if (window() && !m_texConnected.load(std::memory_order_acquire))
        {
            QObject::connect(
                window(), &QQuickWindow::beforeRendering, this,
                [this]()
                {
                    /* Runs on the render thread with GL context bound. */
                    uploadTextureOnRenderThread();
                },
                Qt::DirectConnection);
            m_texConnected.store(true, std::memory_order_release);
        }
    }

    /* Called from FreeRDP thread (noop_end_paint) — copies dirty rect from
     * GDI buffer to staging buffer while the frame data is still stable.
     * Only touches m_frameBuffer (non-Qt memory), safe for cross-thread call. */
    void copyFrameData(const uint8_t* srcBuffer, uint32_t srcStride,
                       int rx, int ry, int rw, int rh)
    {
        if (!srcBuffer || !m_frameWidth || !m_frameHeight || m_frameBuffer.empty())
            return;

        /* Clamp dirty rect to frame dimensions */
        if (rx < 0) { rw += rx; rx = 0; }
        if (ry < 0) { rh += ry; ry = 0; }
        if (rx + rw > static_cast<int>(m_frameWidth))  rw = m_frameWidth - rx;
        if (ry + rh > static_cast<int>(m_frameHeight)) rh = m_frameHeight - ry;

        if (rw <= 0 || rh <= 0)
            return;

        const int bpp = 4; // BGRA, 4 bytes per pixel
        uint8_t* dst = m_frameBuffer.data();
        const uint32_t dstStride = m_frameWidth * bpp;

        /* Copy dirty rect row by row (GDI stride may differ from full-frame stride) */
        for (int y = 0; y < rh; y++)
        {
            memcpy(dst + (static_cast<size_t>(ry) + y) * dstStride + static_cast<size_t>(rx) * bpp,
                   srcBuffer + (static_cast<size_t>(ry) + y) * srcStride + static_cast<size_t>(rx) * bpp,
                   static_cast<size_t>(rw) * bpp);
        }

        /* Mark dirty region for render thread upload */
		m_uploadNeeded.store(true, std::memory_order_release);
    }

    /* Called from Qt main thread (via QueuedConnection from noop_end_paint).
     * Data was already copied by copyFrameData on the FreeRDP thread. */
    void updateGdiFrame(rdpGdi* /*gdi*/, int /*rx*/, int /*ry*/, int /*rw*/, int /*rh*/)
    {
        /* No data copy needed — copyFrameData ran on the FreeRDP thread.
         * Just trigger a scene graph update so the render thread uploads. */
        update();
    }

    void clearFrame()
    {
        update();
    }

    /* =====================================================================
     * dma_buf 零拷贝（阶段 2）
     *
     * FreeRDP 侧解码完成后不再把 NV12 回读到 CPU，而是把 VAAPI 的 VASurface
     * 导出成 dma_buf 并调用本类注册的回调。分工：
     *
     *   解码线程（回调）：接管 fd（dup）、记录帧、递增序号、排队一次 update()
     *   渲染线程（beforeRendering）：把 fd 导入为 EGLImage，绑到 external 纹理
     *   GUI 线程（updatePaintNode）：渲染节点按 m_renderPath 选择走哪条路径
     *
     * fd 的所有权在 m_dmaBuf 中，由 m_dmaBufMutex 保护：新帧到达时替换并
     * close 旧 fd，析构时关闭最后一个。EGLImage 一旦创建即持有自己的 GEM
     * handle，因此之后关闭 fd 不影响它。
     * ===================================================================== */

    /* 一帧通过 dma_buf 交付的 NV12 图像 */
    struct DmaBufFrame
    {
        int      fd       = -1;
        uint32_t fourcc   = 0;
        uint32_t width    = 0;
        uint32_t height   = 0;
        uint64_t modifier = DRM_FORMAT_MOD_INVALID;
        uint32_t offset[2] = { 0, 0 };
        uint32_t pitch[2]  = { 0, 0 };
        uint32_t role      = 0;  /* H264_DMABUF_ROLE_*，决定这帧往哪个槽位放 */
        uint32_t alignedWidth = 0; /* AVC444 色度分区用的对齐总宽 */
    };

    /* 由 qf-client 在建立连接前调用一次：注册零拷贝帧回调。
     * 此时还没探测过 EGL 能力，回调会先拒绝若干帧（走原有 CPU 路径），
     * 等渲染线程确认能把 dma_buf 导入成 EGLImage 之后才真正接管。 */
    void registerDmaBufCallback()
    {
        h264_dmabuf_set_callback(&RdpViewItem::dmaBufCallback, this);
    }

    /* 由 noop_end_paint（FreeRDP 线程）调用：本帧是否可以跳过 GDI→staging
     * 的 CPU 拷贝。
     *
     * 只有当前确实在用零拷贝纹理渲染（renderPath != 0）时才跳过：此时画面由
     * external 纹理或四张 R8 纹理合成，CPU staging 缓冲不参与显示。
     * 反过来，只要零拷贝没在渲染（还没探测到 EGL 能力、AVC444 只到了一路、
     * 或 FreeRDP 侧已经放弃零拷贝），就必须老老实实拷贝 CPU 帧，否则画面会
     * 停在最后一次零拷贝内容上——连接初期那就是全黑。 */
    bool skipCpuFrameCopy()
    {
        if (!h264_dmabuf_is_enabled())
        {
            if (m_renderPath.exchange(0, std::memory_order_acq_rel) != 0)
                qf::log::warn("view/dmabuf", "零拷贝已关闭，渲染切回 CPU 纹理");
            return false;
        }
        return m_renderPath.load(std::memory_order_acquire) != 0;
    }

    /* FreeRDP 解码线程调用，帧只在渲染线程导入，因此这里不做任何 GL 操作。
     * 返回 TRUE 表示本客户端接管了这帧，FreeRDP 不再做 CPU 回读。 */
    static BOOL dmaBufCallback(const H264_DMABUF_FRAME* frame, void* userdata)
    {
        auto* self = static_cast<RdpViewItem*>(userdata);
        return self->onDmaBufFrame(frame) ? TRUE : FALSE;
    }

    /* 把一帧 dma_buf 存进指定槽位（接管 fd，替换掉旧的）。
     * 调用方必须已经确认过 fd/fourcc/尺寸可用。 */
    void storeDmaBufFrame(DmaBufFrame& slot, bool& dirty, const H264_DMABUF_FRAME* frame)
    {
        const int fd = ::dup(frame->fd);
        if (fd < 0)
        {
            qf::log::error("view/dmabuf", "dup(dma_buf fd={}) 失败，退回 CPU 路径", frame->fd);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_dmaBufMutex);
            if (slot.fd >= 0)
                (void)::close(slot.fd);
            slot.fd           = fd;
            slot.fourcc       = frame->fourcc;
            slot.width        = frame->width;
            slot.height       = frame->height;
            slot.modifier     = frame->modifier;
            slot.offset[0]    = frame->offset[0];
            slot.offset[1]    = frame->offset[1];
            slot.pitch[0]     = frame->pitch[0];
            slot.pitch[1]     = frame->pitch[1];
            slot.role         = frame->role;
            slot.alignedWidth = frame->alignedWidth;
            dirty = true;
        }

        /* 触发一次场景图重绘：渲染线程会在 beforeRendering 里导入这一帧。
         * update() 只能在 GUI 线程调用，这里用排队调用。 */
        QMetaObject::invokeMethod(this, [this] { update(); }, Qt::QueuedConnection);
    }

    bool onDmaBufFrame(const H264_DMABUF_FRAME* frame)
    {
        if (!frame || (frame->fd < 0) || (frame->fourcc != DRM_FORMAT_NV12) ||
            (frame->num_planes < 2) || (frame->width == 0) || (frame->height == 0))
            return false;

        /* EGL 侧还没确认可以把 dma_buf 导入成纹理前一律拒绝，让 FreeRDP
         * 走原有回读路径，避免整帧丢失。 */
        if (!m_dmaBufReady.load(std::memory_order_acquire))
            return false;

        /* AVC444 两条子流走两个槽位：主流（含 AVC420 整帧）进主槽，辅助流进辅槽。
         * 客户端保留各自最新的一帧，在 GPU 上合成 4:4:4。 */
        if (frame->role == H264_DMABUF_ROLE_AVC444_CHROMA)
        {
            m_avc444AlignedWidth.store(frame->alignedWidth, std::memory_order_release);
            storeDmaBufFrame(m_dmaBufAux, m_dmaBufAuxDirty, frame);
            return true;
        }

        if (frame->role == H264_DMABUF_ROLE_AVC444_LUMA)
            m_avc444AlignedWidth.store(frame->alignedWidth, std::memory_order_release);

        storeDmaBufFrame(m_dmaBuf, m_dmaBufDirty, frame);
        return true;
    }

    /* =====================================================================
     * EGL dma_buf 导入（渲染线程）
     * ===================================================================== */

    /* eglCreateImageKHR / eglDestroyImageKHR / glEGLImageTargetTexture2DOES
     * 在 glvnd 托管的 libEGL 中不一定是可链接符号，统一经 eglGetProcAddress 取。 */
    struct EglExtFns
    {
        PFNEGLCREATEIMAGEKHRPROC            createImage = nullptr;
        PFNEGLDESTROYIMAGEKHRPROC           destroyImage = nullptr;
        PFNGLEGLIMAGETARGETTEXTURE2DOESPROC targetTexture = nullptr;
    };

    static const EglExtFns& eglExtFns()
    {
        static const EglExtFns fns = [] {
            EglExtFns f;
            f.createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
                eglGetProcAddress("eglCreateImageKHR"));
            f.destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
            f.targetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
                eglGetProcAddress("glEGLImageTargetTexture2DOES"));
            return f;
        }();
        return fns;
    }

    static bool eglHasExtension(EGLDisplay dpy, const char* wanted)
    {
        if (dpy == EGL_NO_DISPLAY)
            return false;
        const char* exts = eglQueryString(dpy, EGL_EXTENSIONS);
        if (!exts)
            return false;
        const size_t len = strlen(wanted);
        const char* pos = exts;
        while ((pos = strstr(pos, wanted)) != nullptr)
        {
            const bool headOk = (pos == exts) || (pos[-1] == ' ');
            const bool tailOk = (pos[len] == '\0') || (pos[len] == ' ');
            if (headOk && tailOk)
                return true;
            pos += len;
        }
        return false;
    }

    /* 渲染线程第一次运行时探测能力；确认可用才打开 FreeRDP 侧的零拷贝开关，
     * 在此之前所有帧都走 CPU 回读，画面不会缺帧。 */
    void probeEglDmaBufSupport()
    {
        m_eglProbed.store(true, std::memory_order_release);

        const EglExtFns& fns = eglExtFns();
        EGLDisplay dpy = eglGetCurrentDisplay();
        const bool haveImport = eglHasExtension(dpy, "EGL_EXT_image_dma_buf_import");
        /* iHD 导出的 NV12 是 Y_TILED，必须带 modifier 导入，否则布局会错 */
        const bool haveModifiers = eglHasExtension(dpy, "EGL_EXT_image_dma_buf_import_modifiers");

        if (!fns.createImage || !fns.destroyImage || !fns.targetTexture ||
            (dpy == EGL_NO_DISPLAY) || !haveImport || !haveModifiers)
        {
            qf::log::warn("view/dmabuf",
                          "EGL 不支持 dma_buf 导入，保持 CPU 路径 "
                          "(dpy={} create={} modifiers={})",
                          static_cast<const void*>(dpy),
                          fns.createImage ? "ok" : "missing", haveModifiers ? "ok" : "missing");
            return;
        }

        m_dmaBufReady.store(true, std::memory_order_release);
        h264_dmabuf_set_enabled(TRUE);
        qf::log::warn("view/dmabuf", "EGL dma_buf 导入可用，零拷贝已启用 (EGL {} / {})",
                      eglQueryString(dpy, EGL_VENDOR), eglQueryString(dpy, EGL_VERSION));
    }

    /* 把最新的 dma_buf 帧导入成 GL 纹理。整个导入过程持有 m_dmaBufMutex：
     * fd 的生命周期由它保护，解锁后解码线程可能立刻替换并 close 它。
     * 两次完整重绘之间可能同时到达主流与辅助流，两个槽位都要处理。 */
    void importPendingDmaBufFrame()
    {
        if (!m_dmaBufReady.load(std::memory_order_acquire))
            return;

        const EglExtFns& fns = eglExtFns();
        EGLDisplay dpy = eglGetCurrentDisplay();
        if (!fns.createImage || !fns.destroyImage || !fns.targetTexture || (dpy == EGL_NO_DISPLAY))
            return;

        std::lock_guard<std::mutex> lock(m_dmaBufMutex);

        if (m_dmaBufDirty && (m_dmaBuf.fd >= 0))
        {
            m_dmaBufDirty = false;
            if (m_dmaBuf.role == H264_DMABUF_ROLE_AVC444_LUMA)
            {
                if (!importAvc444Slot(0, dpy))
                {
                    disableDmaBufZeroCopy();
                    return;
                }
            }
            else if (!importNv12External(dpy))
                return; /* 内部已经关掉零拷贝 */
        }

        if (m_dmaBufAuxDirty && (m_dmaBufAux.fd >= 0))
        {
            m_dmaBufAuxDirty = false;
            if (!importAvc444Slot(1, dpy))
            {
                disableDmaBufZeroCopy();
                return;
            }
        }

        /* 主流的两张 R8 纹理（Y / UV）就绪即可切到 GPU 合成：它们已经是一张
         * 完整的 4:2:0 画面（服务端 op=1 只发主流时就是这样）。辅助流的两张
         * 是可选增强，到了之后 drawAvc444 会自动把 uUseAux 打开。 */
        if (m_avc444Tex[0][0].load(std::memory_order_acquire) &&
            m_avc444Tex[0][1].load(std::memory_order_acquire) &&
            (m_renderPath.load(std::memory_order_acquire) != 2))
            m_renderPath.store(2, std::memory_order_release);
    }

    /* AVC420：NV12 整图导入为 external 纹理，由驱动做 NV12→RGB。
     * 返回 false 表示零拷贝已被关掉（调用方应停止后续处理）。 */
    bool importNv12External(EGLDisplay dpy)
    {
        const EglExtFns& fns = eglExtFns();

        /* EGL_LINUX_DMA_BUF_EXT 是 eglCreateImageKHR 的 target 参数，
         * 不能放进属性列表（否则会被判 EGL_BAD_PARAMETER 0x300c）。 */
        EGLint attrs[40];
        int n = 0;
        attrs[n++] = EGL_WIDTH;
        attrs[n++] = static_cast<EGLint>(m_dmaBuf.width);
        attrs[n++] = EGL_HEIGHT;
        attrs[n++] = static_cast<EGLint>(m_dmaBuf.height);
        attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[n++] = static_cast<EGLint>(DRM_FORMAT_NV12);
        for (uint32_t pl = 0; pl < 2; pl++)
        {
            attrs[n++] = (pl == 0) ? EGL_DMA_BUF_PLANE0_FD_EXT : EGL_DMA_BUF_PLANE1_FD_EXT;
            attrs[n++] = m_dmaBuf.fd;
            attrs[n++] = (pl == 0) ? EGL_DMA_BUF_PLANE0_OFFSET_EXT : EGL_DMA_BUF_PLANE1_OFFSET_EXT;
            attrs[n++] = static_cast<EGLint>(m_dmaBuf.offset[pl]);
            attrs[n++] = (pl == 0) ? EGL_DMA_BUF_PLANE0_PITCH_EXT : EGL_DMA_BUF_PLANE1_PITCH_EXT;
            attrs[n++] = static_cast<EGLint>(m_dmaBuf.pitch[pl]);
            if (m_dmaBuf.modifier != DRM_FORMAT_MOD_INVALID)
            {
                attrs[n++] = (pl == 0) ? EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT
                                       : EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT;
                attrs[n++] = static_cast<EGLint>(m_dmaBuf.modifier & 0xffffffffu);
                attrs[n++] = (pl == 0) ? EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT
                                       : EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT;
                attrs[n++] = static_cast<EGLint>(m_dmaBuf.modifier >> 32);
            }
        }
        attrs[n++] = EGL_NONE;

        while (glGetError() != GL_NO_ERROR) { /* 清掉渲染过程中遗留的错误 */ }

        const EGLImageKHR img =
            fns.createImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        if (img == EGL_NO_IMAGE_KHR)
        {
            qf::log::error("view/dmabuf", "eglCreateImageKHR 失败 err=0x{:x}，关闭零拷贝退回 CPU 路径",
                           eglGetError());
            disableDmaBufZeroCopy();
            return false;
        }

        /* 外部纹理与对应着色器只在第一次导入时创建 */
        GLuint etex = m_extTexture.load(std::memory_order_acquire);
        bool texCreated = false;
        if (!etex)
        {
            glGenTextures(1, &etex);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, etex);
            /* 外部纹理没有 mipmap，环绕模式必须是 CLAMP_TO_EDGE */
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            texCreated = true;
        }

        GLuint eprog = m_extProgram.load(std::memory_order_acquire);
        if (!eprog)
            eprog = buildExternalProgram();

        if (!etex || !eprog)
        {
            if (texCreated && (m_extTexture.load() == 0))
                glDeleteTextures(1, &etex);
            if (eprog && (m_extProgram.load() == 0))
                glDeleteProgram(eprog);
            fns.destroyImage(dpy, img);
            qf::log::error("view/dmabuf", "external 纹理/着色器创建失败，关闭零拷贝退回 CPU 路径");
            disableDmaBufZeroCopy();
            return false;
        }

        glBindTexture(GL_TEXTURE_EXTERNAL_OES, etex);
        fns.targetTexture(GL_TEXTURE_EXTERNAL_OES, img);
        const GLenum glErr = glGetError();
        if (glErr != GL_NO_ERROR)
        {
            qf::log::error("view/dmabuf", "glEGLImageTargetTexture2DOES 失败 err=0x{:x}", glErr);
            fns.destroyImage(dpy, img);
            if (texCreated && (m_extTexture.load() == 0))
                glDeleteTextures(1, &etex);
            disableDmaBufZeroCopy();
            return false;
        }

        /* 新图已经挂到纹理上，旧图可以释放 */
        const EGLImageKHR old = m_eglImage.exchange(img, std::memory_order_acq_rel);
        if (old != EGL_NO_IMAGE_KHR)
            fns.destroyImage(dpy, old);

        m_extTexture.store(etex, std::memory_order_release);
        m_extProgram.store(eprog, std::memory_order_release);
        m_renderPath.store(1, std::memory_order_release);
        return true;
    }

    /* 把 dma_buf 的单个平面导入为一张 R8 纹理（按原始字节寻址）。 */
    EGLImageKHR createPlaneImage(EGLDisplay dpy, const DmaBufFrame& f, uint32_t plane,
                                 uint32_t height) const
    {
        EGLint attrs[16];
        int n = 0;
        attrs[n++] = EGL_WIDTH;
        attrs[n++] = static_cast<EGLint>(f.width);
        attrs[n++] = EGL_HEIGHT;
        attrs[n++] = static_cast<EGLint>(height);
        attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[n++] = static_cast<EGLint>(DRM_FORMAT_R8);
        attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attrs[n++] = f.fd;
        attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attrs[n++] = static_cast<EGLint>(f.offset[plane]);
        attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attrs[n++] = static_cast<EGLint>(f.pitch[plane]);
        if (f.modifier != DRM_FORMAT_MOD_INVALID)
        {
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[n++] = static_cast<EGLint>(f.modifier & 0xffffffffu);
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[n++] = static_cast<EGLint>(f.modifier >> 32);
        }
        attrs[n++] = EGL_NONE;

        return eglExtFns().createImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    }

    /* 一条 AVC444 子流的 NV12 dma_buf → 两张 R8 纹理：
     *   plane 0 = Y 平面（整高）  plane 1 = UV 交织平面（半高，U/V 在偶/奇字节）
     * AVC444 的色度是按象限重排的，必须拿原始平面自己在着色器里寻址，
     * 不能像 AVC420 那样把 NV12 整图丢给驱动转 RGB。 */
    bool importAvc444Slot(uint32_t role, EGLDisplay dpy)
    {
        const EglExtFns& fns = eglExtFns();
        const DmaBufFrame& f = (role == 0) ? m_dmaBuf : m_dmaBufAux;

        if (!m_avc444Program.load(std::memory_order_acquire))
        {
            const GLuint prog = buildAvc444Program();
            if (!prog)
            {
                qf::log::error("view/dmabuf", "AVC444 合成着色器创建失败，关闭零拷贝退回 CPU 路径");
                return false;
            }
            m_avc444Program.store(prog, std::memory_order_release);
        }

        for (uint32_t pl = 0; pl < 2; pl++)
        {
            const EGLImageKHR img =
                createPlaneImage(dpy, f, pl, (pl == 0) ? f.height : (f.height / 2));
            if (img == EGL_NO_IMAGE_KHR)
            {
                qf::log::error("view/dmabuf",
                               "AVC444 role={} plane={} eglCreateImageKHR(R8) 失败 err=0x{:x}",
                               role, pl, eglGetError());
                return false;
            }

            GLuint tex = m_avc444Tex[role][pl].load(std::memory_order_acquire);
            if (!tex)
            {
                glGenTextures(1, &tex);
                glBindTexture(GL_TEXTURE_2D, tex);
                /* 着色器用 texelFetch 按整数像素取原始字节，过滤方式不影响结果，
                 * 但必须禁止 mipmap 与重复采样。 */
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }

            glBindTexture(GL_TEXTURE_2D, tex);
            fns.targetTexture(GL_TEXTURE_2D, img);
            if (glGetError() != GL_NO_ERROR)
            {
                qf::log::error("view/dmabuf",
                               "AVC444 role={} plane={} glEGLImageTargetTexture2DOES 失败",
                               role, pl);
                fns.destroyImage(dpy, img);
                if ((m_avc444Tex[role][pl].load() == 0) && tex)
                    glDeleteTextures(1, &tex);
                return false;
            }

            const EGLImageKHR old = m_avc444Img[role][pl].exchange(img, std::memory_order_acq_rel);
            if (old != EGL_NO_IMAGE_KHR)
                fns.destroyImage(dpy, old);
            m_avc444Tex[role][pl].store(tex, std::memory_order_release);
        }
        return true;
    }

    /* 导入路径不可用时彻底关掉零拷贝：此后回调一律拒绝，FreeRDP 回到
     * CPU 回读，渲染也切回 CPU 纹理，画面不会冻结在最后一帧零拷贝图像上。 */
    void disableDmaBufZeroCopy()
    {
        m_renderPath.store(0, std::memory_order_release);
        m_dmaBufReady.store(false, std::memory_order_release);
        h264_dmabuf_set_enabled(FALSE);
    }

    /* =====================================================================
     * Scene graph rendering (sync phase, GUI thread)
     *
     * Creates a RenderNode that draws the GL texture inside the scene
     * graph's render pass (where native GL commands are valid).
     * ===================================================================== */
    QSGNode* updatePaintNode(QSGNode* oldNode,
                             QQuickItem::UpdatePaintNodeData*) override
    {
        auto* node = static_cast<RenderNode*>(oldNode);

        if (!m_frameWidth || !m_frameHeight || boundingRect().isEmpty())
        {
            if (boundingRect().isEmpty()) {
                qf::log::info("view/paint", "updatePaintNode: boundingRect empty, skipping");
            }
            delete node;
            return nullptr;
        }

        GLuint tex = m_glTexture.load(std::memory_order_acquire);
        if (!tex)
        {
            /* Texture not yet created — skip rendering until uploadTextureOnRenderThread runs */
            delete node;
            return nullptr;
        }

        if (!node)
        {
            node = new RenderNode();
            node->setFlag(QSGNode::OwnedByParent, false);
            qf::log::info("view/paint",
                "created node: rect={}x{} tex={}",
                static_cast<int>(boundingRect().width()),
                static_cast<int>(boundingRect().height()), tex);
        }

        node->glTexture = &m_glTexture;
        node->program   = &m_program;
        node->vbo       = &m_vbo;
        node->renderPath = &m_renderPath;
        node->extTexture = &m_extTexture;
        node->extProgram = &m_extProgram;

        /* AVC444 GPU 合成（renderPath == 2）：四张 R8 纹理 + 合成着色器 */
        node->avc444Program = &m_avc444Program;
        for (int r = 0; r < 2; r++)
            for (int pl = 0; pl < 2; pl++)
                node->avc444Plane[r][pl] = &m_avc444Tex[r][pl];
        node->avc444AlignedWidth = &m_avc444AlignedWidth;
        node->avc444DesktopW = m_frameWidth;
        node->avc444DesktopH = m_frameHeight;

        /* 物理像素：boundingRect 返回设备无关像素，乘以 devicePixelRatio
         * 得到真实物理像素，确保 glViewport 覆盖整个帧缓冲。 */
        QQuickWindow* vpWin = window();
        double vpDpr = vpWin ? vpWin->devicePixelRatio() : 1.0;
        int rectW = static_cast<int>(std::round(boundingRect().width() * vpDpr));
        int rectH = static_cast<int>(std::round(boundingRect().height() * vpDpr));
        qf::log::debug("view/paint",
            "updatePaintNode: boundingRect={:.0f}x{:.0f} dpr={} vp={}x{}",
            boundingRect().width(), boundingRect().height(), vpDpr, rectW, rectH);
        node->vpW = rectW;
        node->vpH = rectH;

        return node;
    }

    /* =====================================================================
     * Render-thread handler (called from beforeRendering signal)
     *
     * Creates the GL texture on first call, then uploads dirty frame
     * regions via glTexSubImage2D on subsequent calls.
     * ===================================================================== */
    void uploadTextureOnRenderThread()
    {
        if (!m_frameWidth || !m_frameHeight || m_frameBuffer.empty())
            return;

        /* 第一次进入渲染线程时探测 EGL 的 dma_buf 导入能力（需要 GL/EGL
         * 上下文在线），确认可用后 FreeRDP 侧才开始走零拷贝交付。 */
        if (!m_eglProbed.load(std::memory_order_acquire))
            probeEglDmaBufSupport();

        /* 有新到达的 dma_buf 帧就先导入（只影响 external 纹理，与下面的
         * CPU 纹理上传互不干扰）。 */
        importPendingDmaBufFrame();

        /* First-time: create GL texture, shader program, VBO */
        if (m_texInitNeeded.load(std::memory_order_acquire))
        {
            /* Delete old GL resources if any */
            GLuint oldTex = m_glTexture.exchange(0, std::memory_order_acq_rel);
            GLuint oldProg = m_program.exchange(0, std::memory_order_acq_rel);
            GLuint oldVbo = m_vbo.exchange(0, std::memory_order_acq_rel);
            if (oldTex) glDeleteTextures(1, &oldTex);
            if (oldProg) glDeleteProgram(oldProg);
            if (oldVbo) glDeleteBuffers(1, &oldVbo);

            /* Create new GL texture */
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                         static_cast<GLsizei>(m_frameWidth),
                         static_cast<GLsizei>(m_frameHeight),
                         0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            /* Build shader program */
            GLuint prog = buildQuadProgram();

            /* Create VBO */
            GLuint vbo = 0;
            {
                const float verts[] = {
                    -1.0f, -1.0f,  0.0f, 1.0f,
                     1.0f, -1.0f,  1.0f, 1.0f,
                    -1.0f,  1.0f,  0.0f, 0.0f,
                     1.0f,  1.0f,  1.0f, 0.0f
                };
                glGenBuffers(1, &vbo);
                glBindBuffer(GL_ARRAY_BUFFER, vbo);
                glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            }

            m_glTexture.store(tex, std::memory_order_release);
            m_program.store(prog, std::memory_order_release);
            m_vbo.store(vbo, std::memory_order_release);
            m_texInitNeeded.store(false, std::memory_order_release);

            qf::log::info("view/gl", "GL texture {}x{} created on render thread",
                          m_frameWidth, m_frameHeight);
        }

        /* Upload full frame from staging buffer.
         * NOTE: The staging buffer uses full-frame stride (m_frameWidth * 4).
         * Uploading the entire frame avoids stride mismatch issues that would
         * occur if we uploaded only the dirty rect (GL_UNPACK_ROW_LENGTH is
         * needed for sub-rect upload with full-frame stride). */
        if (m_uploadNeeded.load(std::memory_order_acquire))
        {
            GLuint tex = m_glTexture.load(std::memory_order_acquire);
            if (tex && m_frameWidth > 0 && m_frameHeight > 0)
            {
                glBindTexture(GL_TEXTURE_2D, tex);
                glTexSubImage2D(GL_TEXTURE_2D, 0,
                                0, 0,
                                static_cast<GLsizei>(m_frameWidth),
                                static_cast<GLsizei>(m_frameHeight),
                                GL_BGRA_EXT, GL_UNSIGNED_BYTE,
                                m_frameBuffer.data());
            }
            m_uploadNeeded.store(false, std::memory_order_release);
        }
    }

    /* =====================================================================
     * Shader helpers
     * ===================================================================== */

    static GLuint compileShader(GLenum type, const char* source)
    {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[512];
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            qf::log::error("render/shader", "shader compile error ({}): {}",
                           type == GL_VERTEX_SHADER ? "VS" : "FS", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    static GLuint buildQuadProgram()
    {
        const char* vsSrc = R"(
            #version 300 es
            in vec2 aPos;
            in vec2 aTexCoord;
            out vec2 vTexCoord;
            void main() {
                gl_Position = vec4(aPos, 0.0, 1.0);
                vTexCoord = aTexCoord;
            }
        )";
        const char* fsSrc = R"(
            #version 300 es
            precision mediump float;
            in vec2 vTexCoord;
            uniform sampler2D uTexture;
            out vec4 fragColor;
            void main() {
                fragColor = texture(uTexture, vTexCoord);
                fragColor.a = 1.0;
            }
        )";

        GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
        if (!vs || !fs)
        {
            glDeleteShader(vs);
            glDeleteShader(fs);
            return 0;
        }

        GLuint program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);

        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[512];
            glGetProgramInfoLog(program, sizeof(log), nullptr, log);
            qf::log::error("render/shader", "program link error: {}", log);
            glDeleteProgram(program);
            glDeleteShader(vs);
            glDeleteShader(fs);
            return 0;
        }

        glDetachShader(program, vs);
        glDetachShader(program, fs);
        glDeleteShader(vs);
        glDeleteShader(fs);

        return program;
    }

    /* dma_buf 零拷贝帧专用：NV12 由驱动经外部纹理自动转成 RGB，
     * 着色器只做直通，属性/统一变量名与 buildQuadProgram 保持一致，
     * 这样 RenderNode::render() 可以不加区分地绘制两条路径。 */
    static GLuint buildExternalProgram()
    {
        const char* vsSrc = R"(
            #version 300 es
            in vec2 aPos;
            in vec2 aTexCoord;
            out vec2 vTexCoord;
            void main() {
                gl_Position = vec4(aPos, 0.0, 1.0);
                vTexCoord = aTexCoord;
            }
        )";
        const char* fsSrc = R"(
            #version 300 es
            #extension GL_OES_EGL_image_external_essl3 : require
            precision mediump float;
            in vec2 vTexCoord;
            uniform samplerExternalOES uTexture;
            out vec4 fragColor;
            void main() {
                fragColor = vec4(texture(uTexture, vTexCoord).rgb, 1.0);
            }
        )";

        GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
        if (!vs || !fs)
        {
            glDeleteShader(vs);
            glDeleteShader(fs);
            return 0;
        }

        GLuint program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);

        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[512];
            glGetProgramInfoLog(program, sizeof(log), nullptr, log);
            qf::log::error("render/shader", "external program link error: {}", log);
            glDeleteProgram(program);
            glDeleteShader(vs);
            glDeleteShader(fs);
            return 0;
        }

        glDetachShader(program, vs);
        glDetachShader(program, fs);
        glDeleteShader(vs);
        glDeleteShader(fs);

        return program;
    }

    /* AVC444 GPU 合成：四张 R8 纹理（主流/辅助流 × Y/UV 交织平面）在着色器里
     * 复刻 FreeRDP 的 CPU 路径 —— prim_YUV.c 的
     *   general_LumaToYUV444（主流：Y 直取，U/V 半分辨率 2x2 复制）
     *   general_ChromaV2ToYUV444（辅助流：奇数列取 Y 平面左右半区，
     *                             偶数行×偶数列取 U/V 平面的左右半区）
     *   general_YUV444ToRGB_DOUBLE_ROW（2x2 块左上角用拉普拉斯重建色度）
     *   YUV2R/G/B（4:4:4 → RGB）
     * 注意 CPU 侧读回来的是 I420 三平面，而 dma_buf 是 NV12：I420 的 U 平面
     * 第 c 列 = NV12 交织平面的第 2c 字节，V 平面第 c 列 = 第 2c+1 字节，
     * 下面 byteAt 的坐标都按这个换算。 */
    static GLuint buildAvc444Program()
    {
        const char* vsSrc = R"(
            #version 300 es
            in vec2 aPos;
            in vec2 aTexCoord;
            out vec2 vTexCoord;
            void main() {
                gl_Position = vec4(aPos, 0.0, 1.0);
                vTexCoord = aTexCoord;
            }
        )";
        const char* fsSrc = R"(
            #version 300 es
            precision highp float;
            precision highp int;

            in vec2 vTexCoord;
            uniform sampler2D uLumaY;    // 主流 Y 平面（R8）
            uniform sampler2D uLumaUV;   // 主流 NV12 UV 交织平面（R8）
            uniform sampler2D uAuxY;     // 辅助流 Y 平面（R8，内含重排后的色度）
            uniform sampler2D uAuxUV;    // 辅助流 NV12 UV 交织平面（R8）
            uniform vec2 uDesktopSize;   // 桌面尺寸（像素）
            uniform int  uAlignedWidth;  // yuv.c 的 alignedWidth（总宽向上取整到 32）
            uniform int  uUseAux;        // 1=有辅助流，叠它的高频色度；0=只有主流
            out vec4 fragColor;

            /* 按字节取一张 R8 纹理的值（0..255）。texelFetch 精确到像素，
             * 越界夹到边界内（CPU 侧越界读的是缓冲的填充区）。 */
            int byteAt(sampler2D t, int x, int y)
            {
                ivec2 sz = textureSize(t, 0);
                ivec2 c = ivec2(clamp(x, 0, sz.x - 1), clamp(y, 0, sz.y - 1));
                return int(floor(texelFetch(t, c, 0).r * 255.0 + 0.5));
            }

            int clip8(int x) { return (x > 255) ? 255 : ((x < 0) ? 0 : x); }

            /* CONDITIONAL_CLIP（prim_internal.h）：与 clip 结果相差不到 30 就
             * 保留原值，避免把色度误差放大成可见的色边。 */
            int conditionalClip(int inVal, int original)
            {
                int outVal = clip8(inVal);
                int diff = (outVal > original) ? (outVal - original) : (original - outVal);
                return (diff < 30) ? original : outVal;
            }

            /* prim_internal.h 的 >> 8 在 GLSL 里有符号右移语义不保证是算术移位，
             * 用 floor 显式实现（值域内 float 对整数是精确的）。 */
            int shr8(int x) { return int(floor(float(x) * 0.00390625)); }

            /* 合成后 4:4:4 平面在 (px,py) 处的 U/V，不含 Laplacian 修正：
             * 等价于 general_LumaToYUV444 之后再叠 general_ChromaV2ToYUV444。
             * 只有主流时（服务端 op=1 只发主流）B2/B3 就是全部结果，此时
             * 出来的画面与 CPU 侧一致：4:2:0 色度铺满 2x2。 */
            void composedUV(int px, int py, out int u, out int v)
            {
                // B2/B3：主流半分辨率色度，同一值铺满 2x2
                u = byteAt(uLumaUV, 2 * (px >> 1), py >> 1);
                v = byteAt(uLumaUV, 2 * (px >> 1) + 1, py >> 1);

                if (uUseAux == 0)
                    return;

                if ((px & 1) != 0)
                {
                    // B4/B5：辅助流 Y 平面，左半是奇数列 U、右半是奇数列 V
                    int hx = px >> 1;
                    u = byteAt(uAuxY, hx, py);
                    v = byteAt(uAuxY, (uAlignedWidth >> 1) + hx, py);
                }
                else if ((py & 1) != 0)
                {
                    // B6-B9：辅助流的 U/V 平面，按四分之一宽度分成四分
                    int q = px >> 2;
                    int y = py >> 1;
                    int c = 2 * (q + (uAlignedWidth >> 2));
                    if ((px & 3) == 0)
                    {
                        u = byteAt(uAuxUV, 2 * q, y);
                        v = byteAt(uAuxUV, c, y);
                    }
                    else
                    {
                        u = byteAt(uAuxUV, 2 * q + 1, y);
                        v = byteAt(uAuxUV, c + 1, y);
                    }
                }
            }

            void main()
            {
                int px = int(floor(vTexCoord.x * uDesktopSize.x));
                int py = int(floor(vTexCoord.y * uDesktopSize.y));

                int u, v;
                composedUV(px, py, u, v);

                if (((px & 1) == 0) && ((py & 1) == 0))
                {
                    // general_YUV444ToRGB_DOUBLE_ROW：2x2 块左上角由右/下/右下重建
                    int ur, vr, ud, vd, udr, vdr;
                    composedUV(px + 1, py, ur, vr);
                    composedUV(px, py + 1, ud, vd);
                    composedUV(px + 1, py + 1, udr, vdr);
                    u = conditionalClip(4 * u - (ur + ud + udr), u);
                    v = conditionalClip(4 * v - (vr + vd + vdr), v);
                }

                int Y = byteAt(uLumaY, px, py);
                int r = clip8(shr8(256 * Y + 403 * (v - 128)));
                int g = clip8(shr8(256 * Y - 48 * (u - 128) - 120 * (v - 128)));
                int b = clip8(shr8(256 * Y + 475 * (u - 128)));

                fragColor = vec4(float(r), float(g), float(b), 255.0) / 255.0;
            }
        )";

        GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
        if (!vs || !fs)
        {
            glDeleteShader(vs);
            glDeleteShader(fs);
            return 0;
        }

        GLuint program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);

        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[512];
            glGetProgramInfoLog(program, sizeof(log), nullptr, log);
            qf::log::error("render/shader", "avc444 program link error: {}", log);
            glDeleteProgram(program);
            glDeleteShader(vs);
            glDeleteShader(fs);
            return 0;
        }

        glDetachShader(program, vs);
        glDetachShader(program, fs);
        glDeleteShader(vs);
        glDeleteShader(fs);

        return program;
    }

    /* =====================================================================
     * Render-thread cleanup job
     * ===================================================================== */
    class GLResourceCleanupJob : public QRunnable
    {
    public:
        GLResourceCleanupJob(std::atomic<GLuint>& texture,
                             std::atomic<GLuint>& prog,
                             std::atomic<GLuint>& buf,
                             std::atomic<GLuint>& extTexture,
                             std::atomic<GLuint>& extProg,
                             std::atomic<EGLImageKHR>& eglImage,
                             std::atomic<GLuint>& avc444Prog,
                             std::atomic<GLuint> (&avc444Tex)[2][2],
                             std::atomic<EGLImageKHR> (&avc444Img)[2][2])
            : m_texture(texture), m_program(prog), m_vbo(buf),
              m_extTexture(extTexture), m_extProgram(extProg), m_eglImage(eglImage),
              m_avc444Program(avc444Prog), m_avc444Tex(avc444Tex), m_avc444Img(avc444Img)
        {}

        void run() override
        {
            GLuint tex = m_texture.exchange(0, std::memory_order_acq_rel);
            GLuint prog = m_program.exchange(0, std::memory_order_acq_rel);
            GLuint vbo = m_vbo.exchange(0, std::memory_order_acq_rel);
            GLuint etex = m_extTexture.exchange(0, std::memory_order_acq_rel);
            GLuint eprog = m_extProgram.exchange(0, std::memory_order_acq_rel);
            EGLImageKHR eimg = m_eglImage.exchange(EGL_NO_IMAGE_KHR, std::memory_order_acq_rel);
            GLuint aprog = m_avc444Program.exchange(0, std::memory_order_acq_rel);

            if (tex) glDeleteTextures(1, &tex);
            if (prog) glDeleteProgram(prog);
            if (vbo) glDeleteBuffers(1, &vbo);
            if (etex) glDeleteTextures(1, &etex);
            if (eprog) glDeleteProgram(eprog);
            if (aprog) glDeleteProgram(aprog);

            EGLDisplay dpy = eglGetCurrentDisplay();
            auto destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));

            for (int r = 0; r < 2; r++)
            {
                for (int pl = 0; pl < 2; pl++)
                {
                    GLuint atex = m_avc444Tex[r][pl].exchange(0, std::memory_order_acq_rel);
                    if (atex) glDeleteTextures(1, &atex);

                    EGLImageKHR aimg =
                        m_avc444Img[r][pl].exchange(EGL_NO_IMAGE_KHR, std::memory_order_acq_rel);
                    if ((aimg != EGL_NO_IMAGE_KHR) && destroyImage && (dpy != EGL_NO_DISPLAY))
                        destroyImage(dpy, aimg);
                }
            }

            if ((eimg != EGL_NO_IMAGE_KHR) && destroyImage && (dpy != EGL_NO_DISPLAY))
                destroyImage(dpy, eimg);
        }

    private:
        std::atomic<GLuint>& m_texture;
        std::atomic<GLuint>& m_program;
        std::atomic<GLuint>& m_vbo;
        std::atomic<GLuint>& m_extTexture;
        std::atomic<GLuint>& m_extProgram;
        std::atomic<EGLImageKHR>& m_eglImage;
        std::atomic<GLuint>& m_avc444Program;
        std::atomic<GLuint> (&m_avc444Tex)[2][2];
        std::atomic<EGLImageKHR> (&m_avc444Img)[2][2];
    };

    /* =====================================================================
     * Mouse / Keyboard / Clipboard (unchanged)
     * ===================================================================== */

    std::string get_mouse_flags_string(UINT16 flags) {
        std::string buffer{};
        if (flags & PTR_FLAGS_MOVE) buffer += "MOVE, ";
        if (flags & PTR_FLAGS_DOWN) buffer += "DOWN, ";
        if (flags & PTR_FLAGS_BUTTON1) buffer += "BUTTON1 (Left), ";
        if (flags & PTR_FLAGS_BUTTON2) buffer += "BUTTON2 (Right), ";
        if (flags & PTR_FLAGS_BUTTON3) buffer += "BUTTON3 (Middle), ";
        if (flags & PTR_FLAGS_WHEEL) buffer += "WHEEL, ";
        if (flags & PTR_FLAGS_HWHEEL) buffer += "HWHEEL, ";
        return buffer;
    }

    void mouseEventScaleSend(uint32_t mouse_x, uint32_t mouse_y, uint16_t freerdp_mouse_event) {
        if(!m_rdpContext) return;
        uint32_t host_w = freerdp_settings_get_uint32(m_rdpContext->settings, FreeRDP_DesktopWidth);
        uint32_t host_h = freerdp_settings_get_uint32(m_rdpContext->settings, FreeRDP_DesktopHeight);
        uint32_t map_x = mouse_x * host_w / width();
        uint32_t map_y = mouse_y * host_h / height();
        if (!freerdp_input_send_mouse_event(m_rdpContext->input, freerdp_mouse_event, map_x, map_y))
            qf::log::warn("input/mouse", "failed to send mouse event flags={} x={} y={}",
                          freerdp_mouse_event, map_x, map_y);
    }

    /* Qt 鼠标键 → RDP 指针标志。中键对应 PTR_FLAGS_BUTTON3，不是 BUTTON2 */
    static uint16_t mouseButtonToPtrFlags(Qt::MouseButton button) {
        switch (button) {
        case Qt::LeftButton:   return PTR_FLAGS_BUTTON1;
        case Qt::MiddleButton: return PTR_FLAGS_BUTTON3;
        case Qt::RightButton:  return PTR_FLAGS_BUTTON2;
        default:               return 0;
        }
    }

    void mousePressEvent(QMouseEvent* event) override {
        mouseEventScaleSend(event->position().x(), event->position().y(),
                            mouseButtonToPtrFlags(event->button()) | PTR_FLAGS_DOWN);
        event->accept();
    }
    void mouseReleaseEvent(QMouseEvent* event) override {
        mouseEventScaleSend(event->position().x(), event->position().y(),
                            mouseButtonToPtrFlags(event->button()));
        event->accept();
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        rdp_notify_mouse_moved(event->position().x(), event->position().y());
        /* 移动事件只发 MOVE，不能带按键位：按 MS-RDPBCGR，按钮标志不带 DOWN
         * 表示“抬起”，xrdp / gnome-remote-desktop 等严格实现会在第一次移动时
         * 松开按键，导致拖拽失效（上游所有客户端同样只发 MOVE） */
        mouseEventScaleSend(event->position().x(), event->position().y(), PTR_FLAGS_MOVE);
        event->accept();
    }
    void hoverMoveEvent(QHoverEvent* event) override {
        rdp_notify_mouse_moved(event->position().x(), event->position().y());
        mouseEventScaleSend(event->position().x(), event->position().y(), PTR_FLAGS_MOVE);
        event->accept();
    }
    void wheelEvent(QWheelEvent* event) override {
        int delta = event->angleDelta().y();
        uint16_t flags = PTR_FLAGS_WHEEL;
        if (delta < 0) { flags |= PTR_FLAGS_WHEEL_NEGATIVE; delta = -delta; }
        flags |= static_cast<uint16_t>(delta) & WheelRotationMask;
        mouseEventScaleSend(event->position().x(), event->position().y(), flags);
        event->accept();
    }

    /* =====================================================================
     * 修饰键重建 (P0)
     * Wayland 下合成器会吞掉 Super 的按下事件（GNOME/KDE 都是如此），也会吞掉
     * Alt+Tab 这类组合键的抬起事件，结果就是：远端收不到 Win 组合键，或者修饰
     * 键卡住不放。这里以 QKeyEvent::modifiers() 为准，与远端修饰键状态对齐：
     *   - modifiers() 里有、远端却没按下 → 补发按下（Win+R/E/D/A 就是这么来的）
     *   - modifiers() 里没有、远端却按着 → 补发抬起（抬起事件被吞时救回来）
     * 修饰键自身的物理事件仍按原路径转发，靠 m_remoteModDown 避免重复发送。
     * ===================================================================== */
    static int modifierIndexForQtKey(int qkey)
    {
        switch (qkey) {
            case Qt::Key_Shift:   return ModShift;
            case Qt::Key_Control: return ModCtrl;
            case Qt::Key_Alt:     return ModAlt;
            case Qt::Key_Meta:    return ModMeta;
            default:              return -1;
        }
    }

    static Qt::KeyboardModifier modifierFlagForIndex(int idx)
    {
        switch (idx) {
            case ModShift: return Qt::ShiftModifier;
            case ModCtrl:  return Qt::ControlModifier;
            case ModAlt:   return Qt::AltModifier;
            default:       return Qt::MetaModifier;
        }
    }

    static UINT32 modifierScancodeForIndex(int idx)
    {
        switch (idx) {
            case ModShift: return RDP_SCANCODE_LSHIFT;
            case ModCtrl:  return RDP_SCANCODE_LCONTROL;
            case ModAlt:   return RDP_SCANCODE_LMENU;
            default:       return RDP_SCANCODE_LWIN;
        }
    }

    static const char* modifierNameForIndex(int idx)
    {
        switch (idx) {
            case ModShift: return "LSHIFT";
            case ModCtrl:  return "LCONTROL";
            case ModAlt:   return "LMENU";
            default:       return "LWIN";
        }
    }

    void sendModifierKey(int idx, bool down)
    {
        if (!m_rdpContext || !m_rdpContext->input) return;
        freerdp_input_send_keyboard_event_ex(m_rdpContext->input, down ? TRUE : FALSE,
                                             FALSE, modifierScancodeForIndex(idx));
        m_remoteModDown[idx] = down;
    }

    /* 普通按键到达时，按 modifiers() 对齐远端修饰键状态 */
    void syncRemoteModifiers(Qt::KeyboardModifiers modifiers)
    {
        for (int i = 0; i < ModCount; ++i) {
            const bool want = modifiers.testFlag(modifierFlagForIndex(i));
            if (want == m_remoteModDown[i]) continue;
            sendModifierKey(i, want);
            qf::log::info("input/kbd", "{} {} (modifiers=0x{:x})",
                          want ? "synthesize down" : "synthesize up",
                          modifierNameForIndex(i), static_cast<uint32_t>(modifiers));
        }
    }

    /* 释放远端所有仍按下的修饰键（失焦、断开连接时调用） */
    void releaseAllRemoteModifiers()
    {
        if (!m_rdpContext || !m_rdpContext->input) {
            for (int i = 0; i < ModCount; ++i) m_remoteModDown[i] = false;
            return;
        }
        for (int i = 0; i < ModCount; ++i) {
            if (!m_remoteModDown[i]) continue;
            sendModifierKey(i, false);
            qf::log::info("input/kbd", "release {}", modifierNameForIndex(i));
        }
    }

    /* =====================================================================
     * 合成器快捷键抑制 (P1)
     * Wayland 下 GNOME/KDE 在合成器层就吃掉了 Super 组合键（Super+A/N/S…），
     * 按键根本到不了客户端，P0 的修饰键重建也就无从下手。这里通过
     * zwp_keyboard_shortcuts_inhibit_v1 请合成器把前台窗口的快捷键让给客户端
     * （对齐 FreeRDP 官方 wlfreerdp：聚焦时抑制，按右 Ctrl 释放）。
     * ===================================================================== */
    void updateShortcutInhibit()
    {
        QQuickWindow* w = window();
        const bool want = m_rdpContext && w && w->isActive() && !m_inhibitSuspended;
        if (want == m_inhibitRequested)
            return;
        m_inhibitRequested = want;
        qf::kbd::setShortcutsInhibited(w, want);
    }

    /* Qt 的 key() 区分不了左右 Ctrl，只能看原生信息：
     *   - nativeVirtualKey() 是 keysym，右 Ctrl = XK_Control_R = 0xffe4
     *   - nativeScanCode() 是 xkb/X11 keycode，右 Ctrl = 105（左 Ctrl = 37）
     * 两者都带 key()==Key_Control 前置条件，不会把别的键误判成右 Ctrl。 */
    static bool isRightControl(const QKeyEvent* event)
    {
        return event->key() == Qt::Key_Control
               && (event->nativeVirtualKey() == 0xffe4 || event->nativeScanCode() == 105);
    }

    void keyboardUnicodeEventSend(QKeyEvent* event, bool down) {
        if (!m_rdpContext) return;

        const int modIdx = modifierIndexForQtKey(event->key());
        if (modIdx >= 0)
            m_remoteModDown[modIdx] = down;    /* 物理修饰键：状态跟随事件 */
        else
            syncRemoteModifiers(event->modifiers());   /* 普通键：先对齐修饰键 */

        UINT32 freerdp_key_code = qf::to_freerdp_key_code(event);
        if (freerdp_key_code == RDP_SCANCODE_UNKNOWN) {
            uint16_t flags = down ? 0 : KBD_FLAGS_RELEASE;
            if (!event->text().isEmpty())
                freerdp_input_send_unicode_keyboard_event(m_rdpContext->input, flags, event->text().unicode()->unicode());
            return;
        }
        /* Pause 在 RDP 里是一串按键序列而非单个扫描码，FreeRDP 提供了专用接口；
         * 仅未按 Ctrl 时适用（Ctrl+Pause 即 Break，按普通扩展键发送）。
         * 与 FreeRDP 官方 X11 客户端处理一致：只在按下时发一次，抬起不发。 */
        if (freerdp_key_code == RDP_SCANCODE_PAUSE && !m_remoteModDown[ModCtrl]) {
            if (down)
                freerdp_input_send_keyboard_pause_event(m_rdpContext->input);
            return;
        }
        freerdp_input_send_keyboard_event_ex(m_rdpContext->input, down,
                                             down && event->isAutoRepeat(), freerdp_key_code);
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        /* 右 Ctrl 释放快捷键抑制，便于切回本地桌面；重新聚焦时自动恢复 */
        if (!m_inhibitSuspended && isRightControl(event)) {
            m_inhibitSuspended = true;
            updateShortcutInhibit();
            qf::log::info("input/kbd", "右 Ctrl：释放合成器快捷键抑制");
        }
        keyboardUnicodeEventSend(event, true);
        event->accept();
    }
    void keyReleaseEvent(QKeyEvent* event) override { keyboardUnicodeEventSend(event, false); event->accept(); }

    /* Send Ctrl+Alt+Delete to the RDP server (from toolbar button). */
    Q_INVOKABLE void sendCtrlAltDelete()
    {
        if (!m_rdpContext || !m_rdpContext->input)
            return;
        rdpInput* input = m_rdpContext->input;
        freerdp_input_send_keyboard_event_ex(input, TRUE, FALSE, RDP_SCANCODE_LCONTROL);
        freerdp_input_send_keyboard_event_ex(input, TRUE, FALSE, RDP_SCANCODE_LMENU);
        freerdp_input_send_keyboard_event_ex(input, TRUE, FALSE, RDP_SCANCODE_DELETE);
        freerdp_input_send_keyboard_event_ex(input, FALSE, FALSE, RDP_SCANCODE_DELETE);
        freerdp_input_send_keyboard_event_ex(input, FALSE, FALSE, RDP_SCANCODE_LMENU);
        freerdp_input_send_keyboard_event_ex(input, FALSE, FALSE, RDP_SCANCODE_LCONTROL);
    }

    static QImage imageFromDib(const QByteArray& dib) {
        if (dib.size() < 40) return {};
        const uchar* bytes = reinterpret_cast<const uchar*>(dib.constData());
        const quint32 headerSize = qFromLittleEndian<quint32>(bytes);
        if (headerSize < 12 || static_cast<qsizetype>(headerSize) > dib.size()) return {};
        quint16 bitCount = 0; quint32 compression = 0; quint32 colorUsed = 0;
        if (headerSize >= 40 && dib.size() >= 40) {
            bitCount = qFromLittleEndian<quint16>(bytes + 14);
            compression = qFromLittleEndian<quint32>(bytes + 16);
            colorUsed = qFromLittleEndian<quint32>(bytes + 32);
        }
        quint32 colorTableBytes = 0;
        if (colorUsed > 0) colorTableBytes = colorUsed * 4;
        else if (bitCount > 0 && bitCount <= 8) colorTableBytes = (1u << bitCount) * 4;
        const quint32 bitfieldsBytes = (headerSize == 40 && compression == 3) ? 12 : 0;
        const quint32 pixelOffset = 14 + headerSize + bitfieldsBytes + colorTableBytes;
        const quint32 fileSize = 14 + static_cast<quint32>(dib.size());
        QByteArray bmp; bmp.reserve(static_cast<qsizetype>(fileSize));
        bmp.append('B'); bmp.append('M');
        auto appendLe16 = [&bmp](quint16 v) { char buf[2]; qToLittleEndian(v, (uchar*)buf); bmp.append(buf, 2); };
        auto appendLe32 = [&bmp](quint32 v) { char buf[4]; qToLittleEndian(v, (uchar*)buf); bmp.append(buf, 4); };
        appendLe32(fileSize); appendLe16(0); appendLe16(0); appendLe32(pixelOffset);
        bmp.append(dib);
        return QImage::fromData(bmp, "BMP");
    }

    void updateClipboardFilesFromRemote(const std::vector<QString>& paths) {
        if (!m_qfClientContext || !m_qfClientContext->cliprdr_client_context_) return;
        if (paths.empty()) return;
        QList<QUrl> urls;
        for (const auto& path : paths)
            if (QFileInfo::exists(path)) urls.append(QUrl::fromLocalFile(path));
        if (urls.empty()) return;
        m_clipboardDataFromRemote = true;
        auto* data = new QMimeData(); data->setUrls(urls);
        QGuiApplication::clipboard()->setMimeData(data);
        m_clipboardDataFromRemote = false;
    }

    void updateClipboardDataFromRemote(const QByteArray& data, uint32_t formatId, const QString& formatName) {
        if (!m_qfClientContext || !m_qfClientContext->cliprdr_client_context_) return;
        m_clipboardDataFromRemote = true;
        if (formatName == QStringLiteral("PNG")) {
            QImage image = QImage::fromData(data, "PNG");
            if (!image.isNull()) QGuiApplication::clipboard()->setImage(image);
        } else if (formatId == CF_DIB || formatId == CF_DIBV5) {
            QImage image = imageFromDib(data);
            if (!image.isNull()) QGuiApplication::clipboard()->setImage(image);
        } else if(formatId == CF_UNICODETEXT) {
            qsizetype charCount = data.size() / static_cast<qsizetype>(sizeof(char16_t));
            const char16_t* textData = reinterpret_cast<const char16_t*>(data.constData());
            if (charCount > 0 && textData[charCount - 1] == u'\0') --charCount;
            QGuiApplication::clipboard()->setText(QString::fromUtf16(textData, charCount));
        }
        m_clipboardDataFromRemote = false;
    }

    QString clipboardDisplayName(const QFileInfo& root, const QFileInfo& fileInfo) const {
        QString displayName = root.fileName();
        if (root.absoluteFilePath() != fileInfo.absoluteFilePath()) {
            QDir rootDir(root.absoluteFilePath());
            displayName += "/" + rootDir.relativeFilePath(fileInfo.absoluteFilePath());
        }
        displayName.replace("/", "\\"); return displayName;
    }

    void appendClipboardInfoFile(const QFileInfo& root, const QFileInfo& fileInfo) {
		qf::clipboard_info_file_t c;
		c.display_name_ = clipboardDisplayName(root, fileInfo);
		c.local_path_ = fileInfo.absoluteFilePath(); c.total_ = fileInfo.size(); c.is_directory_ = fileInfo.isDir();
		{
			std::lock_guard<std::mutex> lock(m_qfClientContext->clipboard_info_files_mutex_);
			auto it = std::find_if(m_qfClientContext->clipboard_info_files_.begin(),
				m_qfClientContext->clipboard_info_files_.end(),
				[&](const qf::clipboard_info_file_t& f){ return f.local_path_ == fileInfo.absoluteFilePath(); });
			if (it == m_qfClientContext->clipboard_info_files_.end())
				m_qfClientContext->clipboard_info_files_.push_back(c);
		}
		if (!fileInfo.isDir()) return;
		QDir dir(fileInfo.absoluteFilePath());
		for (const QString& f : dir.entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot))
			appendClipboardInfoFile(root, QFileInfo(dir.filePath(f)));
	}

    void dataChangedCallback() {
        if (!m_qfClientContext) return;
        auto& clipboardContext = m_qfClientContext->cliprdr_client_context_;
        if(!clipboardContext) return;
        if (m_clipboardDataFromRemote) return;
        auto RemoteClipboardFormatList = [&,this](uint32_t fid, const char* fname) {
            CLIPRDR_FORMAT_LIST fl = {}; CLIPRDR_FORMAT f = {};
            f.formatId = fid; f.formatName = const_cast<char*>(fname);
            fl.numFormats = 1; fl.formats = &f;
            clipboardContext->ClientFormatList(clipboardContext, &fl);
        };
        QClipboard* cb = QGuiApplication::clipboard();
        const QMimeData* md = cb->mimeData();
        if (md->hasUrls()) {
            QByteArray uriList;
            {
                std::lock_guard<std::mutex> lock(m_qfClientContext->clipboard_info_files_mutex_);
                m_qfClientContext->clipboard_info_files_.clear();
            }
            for (const QUrl& url : md->urls()) {
                if (url.isLocalFile()) {
                    QFileInfo file(url.toLocalFile());
                    if (!file.isDir() && !file.isFile()) continue;
                    appendClipboardInfoFile(file, file);
                    uriList.append(url.toEncoded()); uriList.append('\n');
                }
            }
            if (m_qfClientContext->clipboard_info_files_.empty()) return;
            if (m_qfClientContext->cliprdr_file_context_) {
                cliprdr_file_context_set_locally_available(m_qfClientContext->cliprdr_file_context_, TRUE);
                cliprdr_file_context_update_client_data(m_qfClientContext->cliprdr_file_context_,
                    uriList.constData(), static_cast<size_t>(uriList.size()));
            }
            RemoteClipboardFormatList(qf::CLIPBOARD_FORMAT_FILE, qf::CLIPBOARD_FORMAT_FILE_NAME);
        } else if (md->hasText()) {
            if (m_qfClientContext->cliprdr_file_context_)
                cliprdr_file_context_set_locally_available(m_qfClientContext->cliprdr_file_context_, FALSE);
            RemoteClipboardFormatList(CF_UNICODETEXT, nullptr);
        } else if (md->hasImage()) {
            if (m_qfClientContext->cliprdr_file_context_)
                cliprdr_file_context_set_locally_available(m_qfClientContext->cliprdr_file_context_, FALSE);
            CLIPRDR_FORMAT_LIST fl = {}; CLIPRDR_FORMAT formats[2] = {};
            formats[0].formatId = qf::CLIPBOARD_FORMAT_PNG; formats[0].formatName = const_cast<char*>("PNG");
            formats[1].formatId = CF_DIB; formats[1].formatName = nullptr;
            fl.numFormats = 2; fl.formats = formats;
            clipboardContext->ClientFormatList(clipboardContext, &fl);
        }
    }

signals:
    void rdpGeometryChanged();
    void clipboardDataResponseFromRemote();
    void fullscreenChanged();

private:
    /* 修饰键重建状态：远端当前是否按着 Shift/Ctrl/Alt/Win（见 syncRemoteModifiers） */
    enum ModIndex { ModShift = 0, ModCtrl, ModAlt, ModMeta, ModCount };
    bool                      m_remoteModDown[ModCount] = { false, false, false, false };
    QMetaObject::Connection   m_windowActiveConn;

    /* 合成器快捷键抑制状态（见 updateShortcutInhibit） */
    bool                      m_inhibitRequested = false;   /* 是否已请求抑制 */
    bool                      m_inhibitSuspended = false;   /* 右 Ctrl 临时释放，聚焦后复位 */

    /* Frame buffer — CPU-side copy of the decoded frame, uploaded to GL texture */
    std::vector<uint8_t> m_frameBuffer;
    uint32_t             m_frameWidth  = 0;
    uint32_t             m_frameHeight = 0;

    /* Dirty rect tracking for incremental texture upload */
    std::atomic<bool>    m_uploadNeeded{false};

    /* GL resources — atomically published for render thread access */
    std::atomic<GLuint>  m_glTexture{0};
    std::atomic<GLuint>  m_program{0};
    std::atomic<GLuint>  m_vbo{0};
    std::atomic<bool>    m_texInitNeeded{true};
    std::atomic<bool>    m_texConnected{false};

    /* --- dma_buf 零拷贝状态（阶段 2 单流 + 阶段 3 AVC444 双流） --------- */
    std::mutex                m_dmaBufMutex;            /* 保护下面四个槽位字段 */
    DmaBufFrame               m_dmaBuf;                 /* 主流（AVC420 整帧 / AVC444 主流） */
    bool                      m_dmaBufDirty = false;    /* 主槽有新帧还没导入成 EGLImage */
    DmaBufFrame               m_dmaBufAux;              /* AVC444 辅助流（色度） */
    bool                      m_dmaBufAuxDirty = false;
    std::atomic<bool>         m_eglProbed{false};       /* EGL 能力只探测一次 */
    std::atomic<bool>         m_dmaBufReady{false};     /* EGL 已确认可导入 dma_buf */
    std::atomic<int>          m_renderPath{0};          /* 0=CPU 纹理，1=external，2=AVC444 GPU 合成 */
    std::atomic<GLuint>       m_extTexture{0};
    std::atomic<GLuint>       m_extProgram{0};
    std::atomic<EGLImageKHR>  m_eglImage{EGL_NO_IMAGE_KHR};

    /* AVC444 GPU 合成：四张 R8 纹理 [role][plane]，role 0=主流 1=辅助流，
     * plane 0=Y 平面 1=NV12 交织 UV 平面 */
    std::atomic<GLuint>       m_avc444Tex[2][2] = {};
    std::atomic<EGLImageKHR>  m_avc444Img[2][2] = {};
    std::atomic<GLuint>       m_avc444Program{0};
    std::atomic<uint32_t>     m_avc444AlignedWidth{0};

    int                               m_rdpWidth = 0;
    int                               m_rdpHeight = 0;
    rdpContext*                       m_rdpContext = nullptr;
    std::shared_ptr<qf::client_t>     m_qfClientContext;
    bool                              m_clipboardDataFromRemote = false;
    bool                              m_fullscreen = false;
};
