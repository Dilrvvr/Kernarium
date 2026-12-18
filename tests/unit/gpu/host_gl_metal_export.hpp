// SPDX-License-Identifier: GPL-2.0-or-later

// What the tests of the host GL contexts' Metal texture export share: the
// export of a GL texture to a Metal texture through EGL_MESA_gl_interop, as the
// renderer asks for it, and what the driver answers.
#pragma once

#include "host_gl_context_rig.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <GL/mesa_glinterop.h>
#include <GL/zink_interop_public.h>

#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace uml::gpu::testing::rig {

struct Exported {
    bool offered {};
    bool busy {};
    void* texture {};
};

/* What the current context's export of `texture` to Metal answers: whether
 * the driver offers the export at all, whether it says the texture is busy,
 * and the Metal texture. */
[[nodiscard]] inline Exported exportMetalTexture(Rig& rig, GLuint texture, std::uint32_t flags)
{
    using ExportObject = PFNMESAGLINTEROPEGLEXPORTOBJECTPROC;
    const auto exportObject = reinterpret_cast<ExportObject>(
        eglGetProcAddress("eglGLInteropExportObjectMESA"));
    if (exportObject == nullptr)
        return {};
    zink_interop_metal_texture metal {.flags = flags};
    mesa_glinterop_export_in in {};
    in.version = 2;
    in.target = GL_TEXTURE_2D;
    in.obj = texture;
    in.access = MESA_GLINTEROP_ACCESS_READ_ONLY;
    in.out_driver_data_size = sizeof(metal);
    in.out_driver_data = &metal;
    mesa_glinterop_export_out out {};
    out.version = 1;
    out.dmabuf_fd = -1;
    const int result = exportObject(
        static_cast<EGLDisplay>(rig.display()), eglGetCurrentContext(), &in, &out);
    if (out.dmabuf_fd >= 0)
        ::close(out.dmabuf_fd);
    if (result != MESA_GLINTEROP_SUCCESS ||
        out.out_driver_data_written < sizeof(metal) || metal.version < 1) {
        return {};
    }
    return {
        .offered = true,
        .busy = (metal.flags & ZINK_INTEROP_METAL_TEXTURE_FLAG_BUSY) != 0,
        .texture = metal.texture,
    };
}

/* Whether the host offers the export at all. */
[[nodiscard]] inline bool exportOffered(Rig& rig)
{
    auto* const display = static_cast<EGLDisplay>(rig.display());
    const char* const extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (extensions == nullptr ||
        std::strstr(extensions, "EGL_MESA_gl_interop") == nullptr) {
        std::fputs("the Metal texture export is not offered on this host\n", stderr);
        return false;
    }
    return true;
}

} // namespace uml::gpu::testing::rig
