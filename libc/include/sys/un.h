#ifndef _SYS_UN_H
#define _SYS_UN_H
#include <sys/socket.h>
/* Unix domain socket address. Names are kept by the kernel, not created as files; a path name
   is released when its socket closes. A name starting with a zero byte is abstract. */
struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[108];
};
#endif
