#ifndef ARCH_CC_H
#define ARCH_CC_H

#define LWIP_NO_INTTYPES_H 1
#define U8_F  "u"
#define X8_F  "x"
#define U16_F "u"
#define S16_F "d"
#define X16_F "x"
#define U32_F "lu"
#define S32_F "ld"
#define X32_F "lx"
#define SZT_F "u"

_Noreturn void ethernet_port_fatal(const char *message);
#define LWIP_PLATFORM_DIAG(x)   do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) ethernet_port_fatal(x)
#define LWIP_RAND()             lwip_rand()
unsigned int lwip_rand(void);

#endif
