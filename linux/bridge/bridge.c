#define _DEFAULT_SOURCE

#include "protocol.h"
#include "solid_ipc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

_Static_assert(SSD_CMD_HEADER_SIZE == 13 && SSD_CPL_HEADER_SIZE == 4,
               "expected the current command and completion header layout");
_Static_assert(SSD_LBA_SIZE == SOLID_IPC_BLOCK_BYTES, "block size mismatch");
_Static_assert(SSD_OP_READ == SOLID_IPC_OP_READ &&
               SSD_OP_WRITE == SOLID_IPC_OP_WRITE &&
               SSD_OP_FLUSH == SOLID_IPC_OP_FLUSH &&
               SSD_OP_DISCARD == SOLID_IPC_OP_DISCARD, "opcode mismatch");

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)get_le16(p) | ((uint32_t)get_le16(p + 2) << 16);
}

static int configure_uart(int fd)
{
    struct termios settings;
 
    if (tcgetattr(fd, &settings) < 0)
        return -1;
    cfmakeraw(&settings);
    settings.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
    settings.c_cflag |= CS8 | CLOCAL | CREAD;
    settings.c_iflag &= ~(IXON | IXOFF | IXANY);
    settings.c_cc[VMIN] = 0;
    settings.c_cc[VTIME] = 0;
    if (cfsetispeed(&settings, B115200) < 0 || cfsetospeed(&settings, B115200) < 0)
        return -1;
    return tcsetattr(fd, TCSAFLUSH, &settings);
}

static int64_t monotonic_ms(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int wait_fd(int fd, short events, int64_t deadline)
{
    struct pollfd port = { .fd = fd, .events = events };

    for (;;) {
        int64_t now = monotonic_ms();
        if (now < 0)
            return -1;
        if (now >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }

        int ready = poll(&port, 1, (int)(deadline - now));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return -1;
        if (!ready) {
            errno = ETIMEDOUT;
            return -1;
        }
        return port.revents;
    }
}

static int connect_tcp(const struct sockaddr_in *peer, int64_t deadline)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (const struct sockaddr *)peer, sizeof(*peer)) == 0)
        return fd;

    if (errno == EINPROGRESS || errno == EINTR) {
        if (wait_fd(fd, POLLOUT, deadline) >= 0) {
            int error;
            socklen_t size = sizeof(error);

            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0) {
                if (!error)
                    return fd;
                errno = error;
            }
        }
    }

    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static int stream_transfer(int fd, uint8_t *data, size_t size, int sending,
                           int tcp, int64_t deadline)
{
    const short events = sending ? POLLOUT : POLLIN;

    while (size) {
        int ready = wait_fd(fd, events, deadline);
        if (ready < 0)
            return -1;
        if (!(ready & events) || (!tcp && (ready & (POLLERR | POLLHUP | POLLNVAL)))) {
            errno = EIO;
            return -1;
        }

        ssize_t n;
        if (!sending)
            n = read(fd, data, size);
        else if (tcp)
            n = send(fd, data, size, MSG_NOSIGNAL);
        else
            n = write(fd, data, size);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0) {
            if (!n)
                errno = EIO;
            return -1;
        }
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

static int transfer_blocks(int fd, int tcp, uint8_t op, uint16_t cid,
                           uint64_t lba, uint16_t blocks, uint8_t *data,
                           int64_t deadline)
{
    uint8_t command[SSD_CMD_HEADER_SIZE] = {op, (uint8_t)cid, (uint8_t)(cid >> 8)};
    uint8_t completion[SSD_CPL_HEADER_SIZE];
    const uint16_t nlb = blocks ? blocks - 1U : 0U;
    const size_t data_size = (size_t)blocks * SSD_LBA_SIZE;

    for (unsigned int i = 0; i < 8; ++i)
        command[3 + i] = (uint8_t)(lba >> (i * 8U));
    command[11] = (uint8_t)nlb;
    command[12] = (uint8_t)(nlb >> 8);
    if (stream_transfer(fd, command, sizeof(command), 1, tcp, deadline) < 0 ||
        (op == SSD_OP_WRITE && stream_transfer(fd, data, data_size, 1, tcp, deadline) < 0) ||
        stream_transfer(fd, completion, sizeof(completion), 0, tcp, deadline) < 0)
        return -1;

    if (get_le16(completion) != cid) {
        errno = EPROTO;
        return -1;
    }
    uint16_t status = get_le16(completion + 2);
    if (status != SOLID_OK)
        return status;
    if (op == SSD_OP_READ && stream_transfer(fd, data, data_size, 0, tcp, deadline) < 0)
        return -1;
    return 0;
}

static int serve_requests(int uart, const struct sockaddr_in *peer, int control)
{
    static uint8_t request[SOLID_IPC_REQUEST_HEADER + SOLID_IPC_MAX_BYTES];
    static uint8_t reply[SOLID_IPC_REPLY_HEADER + SOLID_IPC_MAX_BYTES];
    uint16_t cid = 0;

    for (;;) {
        ssize_t received = read(control, request, sizeof(request));
        if (received < 0 && errno == EINTR)
            continue;
        if (received < (ssize_t)SOLID_IPC_REQUEST_HEADER) {
            if (received >= 0)
                errno = EPROTO;
            perror("read /dev/solidctl");
            return 1;
        }

        const uint32_t op = get_le32(request + 4);
        const uint32_t lba = get_le32(request + 8);
        const uint32_t length = get_le32(request + 12);
        const int reading = op == SOLID_IPC_OP_READ;
        const int discarding = op == SOLID_IPC_OP_DISCARD;
        const int flushing = op == SOLID_IPC_OP_FLUSH;
        int status = 1;

        if ((flushing && lba == 0U && length == 0U &&
             (size_t)received == SOLID_IPC_REQUEST_HEADER) ||
            ((reading || discarding || op == SOLID_IPC_OP_WRITE) && length &&
            length <= SOLID_IPC_MAX_BYTES && length % SSD_LBA_SIZE == 0 &&
            (size_t)received == SOLID_IPC_REQUEST_HEADER + (op == SOLID_IPC_OP_WRITE ? length : 0U))) {
            uint8_t *data = reading ? reply + SOLID_IPC_REPLY_HEADER :
                                      request + SOLID_IPC_REQUEST_HEADER;
            int64_t now = monotonic_ms();

            status = now < 0 ? -1 : 0;
            const int64_t deadline = now + SOLID_IPC_TIMEOUT_MS - 2000;
            const uint16_t max_blocks = !peer ? 1U :
                discarding ? SSD_MAX_BLOCKS : reading ? SSD_TCP_READ_MAX_BLOCKS : SSD_TCP_WRITE_MAX_BLOCKS;
            uint32_t offset = 0;
            while (status == 0) {
                uint16_t blocks = (length - offset) / SSD_LBA_SIZE;
                if (blocks > max_blocks)
                    blocks = max_blocks;

                /* The STM32 firmware accepts one command per TCP connection. */
                int fd = peer ? connect_tcp(peer, deadline) : uart;
                if (fd < 0) {
                    status = -1;
                    break;
                }
                status = transfer_blocks(fd, peer != NULL, (uint8_t)op, ++cid,
                                         (uint64_t)lba + offset / SSD_LBA_SIZE,
                                         blocks, data + offset, deadline);
                if (peer) {
                    int error = errno;
                    close(fd);
                    errno = error;
                }
                offset += blocks * SSD_LBA_SIZE;
                if (offset == length)
                    break;
            }

            if (status < 0)
                perror(peer ? "TCP transaction" : "UART transaction");
            else if (status)
                fprintf(stderr, "STM32 returned status 0x%04x at CID %u\n",
                        (unsigned int)status, (unsigned int)cid);
        } else {
            fputs("Invalid kernel request\n", stderr);
        }

        memcpy(reply, request, 4);
        memset(reply + 4, 0, 4);
        reply[4] = status != 0;
        size_t reply_size = SOLID_IPC_REPLY_HEADER + (reading && status == 0 ? length : 0);
        ssize_t sent;
        do {
            sent = write(control, reply, reply_size);
        } while (sent < 0 && errno == EINTR);
        if (sent != (ssize_t)reply_size) {
            if (sent >= 0)
                errno = EIO;
            perror("write /dev/solidctl");
            return 1;
        }
        if (status < 0 && !peer) {
            fputs("UART stream lost. Reinitialize HIL before restarting the bridge.\n", stderr);
            return 1;
        }
    }
}

int main(int argc, char **argv)
{
    struct sockaddr_in peer = { .sin_family = AF_INET };
    const int tcp = argc == 4 && strcmp(argv[1], "--tcp") == 0;
    int uart = -1;

    if (tcp) {
        char *end;
        unsigned long port = strtoul(argv[3], &end, 10);
        if (end == argv[3] || *end || port == 0 || port > 65535 ||
            inet_pton(AF_INET, argv[2], &peer.sin_addr) != 1) {
            fputs("Expected an IPv4 address and a TCP port from 1 to 65535\n", stderr);
            return 2;
        }
        peer.sin_port = htons((uint16_t)port);
    } else if (argc == 2 && strcmp(argv[1], "--tcp") != 0) {
        uart = open(argv[1], O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (uart < 0) {
            perror(argv[1]);
            return 1;
        }
        if (configure_uart(uart) < 0) {
            perror("UART configuration");
            close(uart);
            return 1;
        }
    } else {
        fprintf(stderr, "Usage: %s <ST-LINK serial device> | --tcp <IPv4> <port>\n",
                argv[0]);
        return 2;
    }

    int control = open("/dev/solidctl", O_RDWR | O_CLOEXEC);
    if (control < 0) {
        perror("open /dev/solidctl");
        if (uart >= 0)
            close(uart);
        return 1;
    }

    puts("SOLID bridge ready");
    fflush(stdout);
    int result = serve_requests(uart, tcp ? &peer : NULL, control);
    close(control);
    if (uart >= 0)
        close(uart);
    return result;
}
