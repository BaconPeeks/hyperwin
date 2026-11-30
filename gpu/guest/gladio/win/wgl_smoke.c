#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>

static const char *kClass = "HyperWinGladioWglSmoke";

int main(void)
{
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = kClass;
    if (!RegisterClassA(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return 10;
    HWND wnd = CreateWindowExA(0, kClass, "Gladio WGL smoke", WS_OVERLAPPEDWINDOW,
                               80, 80, 128, 128, NULL, NULL, wc.hInstance, NULL);
    if (!wnd) { printf("window: %lu\n", GetLastError()); return 11; }
    ShowWindow(wnd, SW_SHOW);

    HDC dc = GetDC(wnd);
    PIXELFORMATDESCRIPTOR pfd = {0};
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.iLayerType = PFD_MAIN_PLANE;
    int pf = ChoosePixelFormat(dc, &pfd);
    if (!pf || !SetPixelFormat(dc, pf, &pfd)) { printf("pixel format: %lu\n", GetLastError()); return 12; }

    HGLRC rc = wglCreateContext(dc);
    if (!rc) { printf("wglCreateContext failed (GetLastError=%lu)\n", GetLastError()); return 13; }
    if (!wglMakeCurrent(dc, rc)) { printf("wglMakeCurrent failed\n"); return 14; }
    const GLubyte *renderer = glGetString(GL_RENDERER);
    printf("renderer: %s\n", renderer ? (const char *)renderer : "null");
    glViewport(0, 0, 64, 64);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    glColor4f(1, 0, 0, 1); glVertex2f(-0.8f, -0.8f);
    glColor4f(1, 0, 0, 1); glVertex2f( 0.8f, -0.8f);
    glColor4f(1, 0, 0, 1); glVertex2f( 0.0f,  0.8f);
    glEnd();
    glFlush();

    GLubyte pixel[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    printf("centre: %u %u %u %u\n", pixel[0], pixel[1], pixel[2], pixel[3]);
    int pass = pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 0 && pixel[3] == 255;
    SwapBuffers(dc);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    ReleaseDC(wnd, dc);
    DestroyWindow(wnd);
    printf("WGL Gladio: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 15;
}
