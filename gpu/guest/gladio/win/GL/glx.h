#ifndef HYPERWIN_GLADIO_GLX_TYPES_H
#define HYPERWIN_GLADIO_GLX_TYPES_H

typedef struct _XDisplay Display;
typedef unsigned long XID;
typedef XID GLXDrawable;
typedef XID GLXWindow;
typedef XID GLXPixmap;
typedef XID GLXPbuffer;
typedef struct __GLXcontextRec *GLXContext;
typedef struct __GLXFBConfigRec *GLXFBConfig;
typedef int Bool;
typedef struct { int depth; int class; } XVisualInfo;

#endif
