/*
 * pelcosrv.c — UDP PELCO-D to /dev/ttyS2 bridge
 *
 * Opens ttyS2 exactly like printf/shell redirection does — raw O_WRONLY,
 * no termios changes — then writes 7-byte PELCO-D frames straight through.
 *
 * Usage:  pelcosrv [-p 30000] [-d /dev/ttyS2] [-v]
 *
 * Liveness: send "HELLO" (5 bytes) UDP → replies "PELCOSRV" (8 bytes)
 *
 * Build:
 *   arm-linux-gnueabihf-gcc -O2 -static -march=armv7-a -mfpu=vfpv3-d16 \
 *       -mfloat-abi=hard -o pelcosrv pelcosrv.c
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define PELCO_LEN        7
#define PELCO_SYNC       0xFF
#define HELLO_REQ        "HELLO"
#define HELLO_REQ_LEN    5
#define HELLO_RESP       "PELCOSRV"
#define HELLO_RESP_LEN   8
#define DEFAULT_UDP_PORT 30000
#define DEFAULT_DEVICE   "/dev/ttyS2"

static volatile int g_running = 1;
static void on_sig(int s) { g_running = 0; (void)s; }

static int pelco_valid(const unsigned char *b, int len)
{
    if (len != PELCO_LEN || b[0] != PELCO_SYNC) return 0;
    return ((b[1]+b[2]+b[3]+b[4]+b[5]) & 0xFF) == b[6];
}

static const char *pelco_name(unsigned char cmd2)
{
    switch(cmd2) {
        case 0x00: return "stop";
        case 0x02: return "right";
        case 0x04: return "left";
        case 0x08: return "up";
        case 0x10: return "down";
        case 0x0A: return "up+right";
        case 0x06: return "up+left";
        case 0x12: return "down+right";
        case 0x14: return "down+left";
        case 0x20: return "zoom-in";
        case 0x40: return "zoom-out";
        case 0x03: return "set-preset";
        case 0x07: return "goto-preset";
        case 0x05: return "clear-preset";
        default:   return "?";
    }
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-p port] [-d device] [-v]\n"
        "  -p  UDP listen port  (default %d)\n"
        "  -d  Serial device    (default %s)\n"
        "  -v  Verbose logging\n"
        "\nLiveness: send \"HELLO\" UDP → replies \"PELCOSRV\"\n"
        "\nExample: %s -v &\n",
        prog, DEFAULT_UDP_PORT, DEFAULT_DEVICE, prog);
}

int main(int argc, char **argv)
{
    int         port    = DEFAULT_UDP_PORT;
    const char *device  = DEFAULT_DEVICE;
    int         verbose = 0;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i],"-p") && i+1<argc) port   = atoi(argv[++i]);
        else if (!strcmp(argv[i],"-d") && i+1<argc) device = argv[++i];
        else if (!strcmp(argv[i],"-v"))              verbose = 1;
        else { usage(argv[0]); return 1; }
    }

    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    /* Open ttyS2 exactly as shell redirection does — just O_WRONLY, no termios */
    int serial_fd = open(device, O_WRONLY | O_NOCTTY);
    if (serial_fd < 0) {
        fprintf(stderr, "pelcosrv: open %s: %s\n", device, strerror(errno));
        return 1;
    }

    /* UDP socket */
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_fd < 0) { perror("socket"); close(serial_fd); return 1; }

    int yes = 1;
    setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_addr.s_addr = INADDR_ANY;
    sa.sin_port        = htons((uint16_t)port);

    if (bind(udp_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        fprintf(stderr, "pelcosrv: bind :%d: %s\n", port, strerror(errno));
        close(udp_fd); close(serial_fd); return 1;
    }

    printf("pelcosrv: UDP :%d -> %s  (send HELLO to probe)\n", port, device);
    fflush(stdout);

    unsigned char buf[512];
    struct sockaddr_in peer;
    socklen_t plen;
    long long n_ok=0, n_bad=0, n_hello=0;

    while (g_running) {
        plen = sizeof(peer);
        ssize_t n = recvfrom(udp_fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&peer, &plen);
        if (n < 0) { if (errno==EINTR) continue; perror("recvfrom"); break; }

        /* liveness probe */
        if (n == HELLO_REQ_LEN && memcmp(buf, HELLO_REQ, HELLO_REQ_LEN) == 0) {
            sendto(udp_fd, HELLO_RESP, HELLO_RESP_LEN, 0,
                   (struct sockaddr *)&peer, plen);
            n_hello++;
            if (verbose)
                printf("pelcosrv: HELLO from %s (#%lld)\n",
                       inet_ntoa(peer.sin_addr), n_hello);
            continue;
        }

        /* PELCO-D frame */
        if (!pelco_valid(buf, (int)n)) {
            n_bad++;
            if (verbose)
                fprintf(stderr, "pelcosrv: bad frame len=%zd from %s\n",
                        n, inet_ntoa(peer.sin_addr));
            continue;
        }

        ssize_t wr = write(serial_fd, buf, PELCO_LEN);
        if (wr != PELCO_LEN) {
            fprintf(stderr, "pelcosrv: write: %s\n", strerror(errno));
        } else {
            n_ok++;
            if (verbose)
                printf("pelcosrv: %s [%02x %02x %02x %02x %02x %02x %02x] #%lld\n",
                       pelco_name(buf[3]),
                       buf[0],buf[1],buf[2],buf[3],buf[4],buf[5],buf[6], n_ok);
            fflush(stdout);
        }
    }

    printf("pelcosrv: done (ok=%lld bad=%lld hello=%lld)\n", n_ok, n_bad, n_hello);
    close(udp_fd);
    close(serial_fd);
    return 0;
}
