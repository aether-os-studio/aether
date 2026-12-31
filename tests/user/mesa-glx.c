#include "graphics-test.h"
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib-xcb.h>
#include <X11/Xutil.h>
#include <xcb/aether.h>

static void check_pixel(Display *display, Window window, int x, int y,
                        unsigned color) {
    XImage *image = XGetImage(display, window, x, y, 1, 1, AllPlanes, ZPixmap);
    CHECK(image);
    unsigned long pixel = XGetPixel(image, 0, 0) & 0xffffff;
    XDestroyImage(image);
    CHECK(pixel == color);
}

static void triangle(void) {
    glColor3ub(32, 96, 128);
    glBegin(GL_TRIANGLES);
    glVertex2f(-0.8f, -0.8f);
    glVertex2f(0.8f, -0.8f);
    glVertex2f(0, 0.8f);
    glEnd();
}

int port_main(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;
    (void)envp;
    Display *display = XOpenDisplay(":0");
    CHECK(display);
    int screen = DefaultScreen(display);
    int attr[] = {GLX_RGBA,
                  GLX_DOUBLEBUFFER,
                  GLX_RED_SIZE,
                  8,
                  GLX_GREEN_SIZE,
                  8,
                  GLX_BLUE_SIZE,
                  8,
                  None};
    XVisualInfo *vi = glXChooseVisual(display, screen, attr);
    CHECK(vi);
    Window root = RootWindow(display, screen);
    Colormap map = XCreateColormap(display, root, vi->visual, AllocNone);
    XSetWindowAttributes attrs = {.colormap = map,
                                  .event_mask = StructureNotifyMask};
    int width = 167, height = 87;
    Window window =
        XCreateWindow(display, root, 32, 32, (unsigned)width, (unsigned)height,
                      0, vi->depth, InputOutput, vi->visual,
                      CWBorderPixel | CWColormap | CWEventMask, &attrs);
    CHECK(window);
    GLXContext context = glXCreateContext(display, vi, NULL, True);
    CHECK(context);
    XMapWindow(display, window);
    XEvent event;
    do {
        XNextEvent(display, &event);
    } while (event.type != MapNotify);
    CHECK(glXMakeCurrent(display, window, context));
    xcb_connection_t *xcb = XGetXCBConnection(display);
    const xcb_query_extension_reply_t *ext =
        xcb_get_extension_data(xcb, &xcb_aether_id);
    CHECK(ext && ext->present);
    GC gc = XCreateGC(display, window, 0, NULL);
    CHECK(gc);
    GLuint list = glGenLists(1);
    CHECK(list);
    glNewList(list, GL_COMPILE);
    triangle();
    glEndList();
    for (unsigned i = 0; i < graphics_frames; i++) {
        if (i == graphics_frames / 2) {
            width = 209;
            height = 131;
            XResizeWindow(display, window, (unsigned)width, (unsigned)height);
            do {
                XNextEvent(display, &event);
            } while (event.type != ConfigureNotify ||
                     event.xconfigure.width != width ||
                     event.xconfigure.height != height);
        }
        unsigned rgb = frame_color(i);
        glViewport(0, 0, width, height);
        glClearColor((float)(rgb >> 16) / 255, (float)((rgb >> 8) & 255) / 255,
                     (float)(rgb & 255) / 255, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        /* Exercise resident geometry as well as transient uploads. */
        if (i & 1)
            triangle();
        else
            glCallList(list);
        glXSwapBuffers(display, window);
        if (i % 223 != 5 && i + 1 != graphics_frames)
            continue;
        CHECK(glGetError() == GL_NO_ERROR);
        check_pixel(display, window, 3, 2, rgb);
        check_pixel(display, window, width / 2, height / 2, 0x206080);
        check_pixel(display, window, width - 3, height - 5, rgb);
        XSetForeground(display, gc, 0xff2244);
        XDrawPoint(display, window, gc, 3, 2);
        check_pixel(display, window, 3, 2, 0xff2244);
        check_pixel(display, window, 4, 2, rgb);
    }
    glFinish();
    XSync(display, False);
    glDeleteLists(list, 1);
    CHECK(glXMakeCurrent(display, None, NULL));
    glXDestroyContext(display, context);
    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    XFreeColormap(display, map);
    XFree(vi);
    XCloseDisplay(display);
    const char message[] = "mesa: GLX resize and interleaved X11 pixels passed";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    return 0;
}
