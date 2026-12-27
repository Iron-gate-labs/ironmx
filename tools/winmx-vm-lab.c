// The first program of a tiny stand-in machine. It takes the place of a Windows machine and
// checks, from inside, what winmx-vm-lab.py promises: the names and primaries of the closed
// network can be reached through the same network card, and nothing else can.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <unistd.h>

static void module(const char *path)
{
    const int file = open(path, O_RDONLY);
    if (file < 0 || syscall(SYS_finit_module, file, "", 0))
        printf("module %s: %s\n", path, strerror(errno));
}

static struct sockaddr_in at(const char *ip, int port)
{
    struct sockaddr_in where = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, ip, &where.sin_addr);
    return where;
}

static void result(int good, const char *what)
{
    printf("%s  %s\n", good ? "ok  " : "FAIL", what);
}

static int opens(const char *ip, int port)
{
    const int wire = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    const struct sockaddr_in where = at(ip, port);
    int error = 0;
    if (connect(wire, (const struct sockaddr *)&where, sizeof where) && errno != EINPROGRESS)
        error = errno;
    struct pollfd ready = {wire, POLLOUT, 0};
    if (!error && poll(&ready, 1, 4000) < 1)
        error = ETIMEDOUT;
    socklen_t size = sizeof error;
    if (!error)
        getsockopt(wire, SOL_SOCKET, SO_ERROR, &error, &size);
    close(wire);
    return !error;
}

// The first address that the server gives for a name, or an empty text.
static const char *lookup(const char *server, const char *name)
{
    static char text[INET_ADDRSTRLEN];
    unsigned char packet[512] = {0x12, 0x34, 1, 0, 0, 1};
    size_t size = 12;
    for (const char *part = name; *part;) {
        const size_t length = strcspn(part, ".");
        packet[size++] = (unsigned char)length;
        memcpy(packet + size, part, length);
        size += length;
        part += length + (part[length] == '.');
    }
    memcpy(packet + size, "\0\0\1\0\1", 5);
    size += 5;
    const int wire = socket(AF_INET, SOCK_DGRAM, 0);
    const struct sockaddr_in where = at(server, 53);
    text[0] = 0;
    sendto(wire, packet, size, 0, (const struct sockaddr *)&where, sizeof where);
    struct pollfd ready = {wire, POLLIN, 0};
    if (poll(&ready, 1, 3000) == 1) {
        const ssize_t got = recv(wire, packet, sizeof packet, 0);
        if (got >= (ssize_t)size + 16 && packet[7])
            inet_ntop(AF_INET, packet + got - 4, text, sizeof text);
    }
    close(wire);
    return text;
}

// What the network offers to a machine that asks for an address, as Windows does.
static void offer(const unsigned char *card, char *ip, int *router)
{
    unsigned char packet[600] = {1, 1, 6, 0, 9, 9, 9, 9};
    packet[10] = 0x80; // Answer to everybody: there is no address yet.
    memcpy(packet + 28, card, 6);
    memcpy(packet + 236, "\x63\x82\x53\x63\x35\1\1\x37\3\1\3\6\xff", 13);
    const int wire = socket(AF_INET, SOCK_DGRAM, 0), yes = 1;
    setsockopt(wire, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
    setsockopt(wire, SOL_SOCKET, SO_BINDTODEVICE, "eth0", 5);
    const struct sockaddr_in here = at("0.0.0.0", 68), all = at("255.255.255.255", 67);
    bind(wire, (const struct sockaddr *)&here, sizeof here);
    sendto(wire, packet, 300, 0, (const struct sockaddr *)&all, sizeof all);
    struct pollfd ready = {wire, POLLIN, 0};
    ip[0] = 0;
    *router = 0;
    if (poll(&ready, 1, 6000) == 1) {
        const ssize_t got = recv(wire, packet, sizeof packet, 0);
        inet_ntop(AF_INET, packet + 16, ip, INET_ADDRSTRLEN);
        for (ssize_t i = 240; i + 1 < got && packet[i] != 255; i += packet[i] ? packet[i + 1] + 2 : 1)
            *router |= packet[i] == 3;
    }
    close(wire);
}

int main(void)
{
    mount("dev", "/dev", "devtmpfs", 0, "");
    const int console = open("/dev/ttyS0", O_RDWR);
    dup2(console, 1);
    setvbuf(stdout, NULL, _IONBF, 0);
    module("/mii.ko");
    module("/8139cp.ko");
    sleep(1);

    const int control = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq card = {.ifr_name = "eth0"};
    result(!ioctl(control, SIOCGIFHWADDR, &card), "the network card for Windows XP works");
    unsigned char number[6];
    memcpy(number, card.ifr_hwaddr.sa_data, 6);
    card.ifr_flags = IFF_UP | IFF_RUNNING;
    ioctl(control, SIOCSIFFLAGS, &card);
    sleep(3);

    char ip[INET_ADDRSTRLEN];
    int router;
    offer(number, ip, &router);
    printf("offered address: %s\n", ip);
    result(!strncmp(ip, "198.18.0.", 9) && !router, "an address of the closed network is offered, and no router");
    struct sockaddr_in own = at(ip[0] ? ip : "198.18.0.59", 0), mask = at("255.255.255.0", 0);
    memcpy(&card.ifr_addr, &own, sizeof own);
    ioctl(control, SIOCSIFADDR, &card);
    memcpy(&card.ifr_netmask, &mask, sizeof mask);
    ioctl(control, SIOCSIFNETMASK, &card);
    sleep(1);

    result(!strcmp(lookup("198.18.0.2", "c3521.z1301.winmx.com"), "198.18.0.2") &&
               !strcmp(lookup("198.18.0.2", "c3529.z1301.winmx.com"), "198.18.0.2"),
           "the names of the peer caches lead to the closed network");
    result(!lookup("198.18.0.2", "example.com")[0], "no other name has an address");
    result(opens("198.18.0.2", 7950), "the peer cache answers");
    result(opens("198.18.0.21", 6699), "the first IronMX primary answers");
    result(opens("198.18.0.22", 6699), "the second IronMX primary answers");
    result(!opens("1.1.1.1", 443), "no way out without a router");

    // Even a program that sets every machine here as its router does not get out.
    int out = 0;
    const char *const all[] = {"198.18.0.1", "198.18.0.2", "198.18.0.21", "198.18.0.22"};
    for (int i = 0; i < 4; ++i) {
        struct rtentry route = {.rt_flags = RTF_UP | RTF_GATEWAY};
        const struct sockaddr_in any = at("0.0.0.0", 0), gate = at(all[i], 0);
        memcpy(&route.rt_dst, &any, sizeof any);
        memcpy(&route.rt_genmask, &any, sizeof any);
        memcpy(&route.rt_gateway, &gate, sizeof gate);
        if (ioctl(control, SIOCADDRT, &route))
            printf("route: %s\n", strerror(errno));
        out |= opens("1.1.1.1", 443) || opens("192.168.1.1", 80) || lookup("1.1.1.1", "example.com")[0];
        ioctl(control, SIOCDELRT, &route);
    }
    result(!out, "no way out through any machine of the closed network");
    puts("done");
    sleep(1);
    reboot(RB_AUTOBOOT);
    return 0;
}
