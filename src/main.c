#define _GNU_SOURCE
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define SERVERADDRVAR "SERVERADDR"
#define SERVERADDRDEFAULT ":8000"

#define SERVERBACKLOG 1024

#define TODO(message)                                                                                                  \
    do {                                                                                                               \
        fprintf(stderr, "%s:%d: TODO: %s\n", __FILE__, __LINE__, message);                                             \
        abort();                                                                                                       \
    } while (0)

int from_interfaces(in_port_t port, struct sockaddr_in *addresses, size_t capacity) {
    struct ifaddrs *ifaddr;
    if (getifaddrs(&ifaddr) == -1) {
        return -1;
    }

    int n = 0;
    for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET || !(ifa->ifa_flags & IFF_UP)) {
            continue;
        }
        if ((size_t)n == capacity) {
            n = -1;
            break;
        }
        memcpy(&addresses[n], ifa->ifa_addr, sizeof addresses[n]);
        addresses[n++].sin_port = port;
    }

    freeifaddrs(ifaddr);
    return n;
}

int from_host(const char *host, in_port_t port, struct sockaddr_in *addresses, size_t capacity) {
    // Sem fixar o socktype, cada endereço viria repetido para TCP, UDP e raw
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        return -1;
    }

    int n = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if ((size_t)n == capacity) {
            n = -1;
            break;
        }
        memcpy(&addresses[n], ai->ai_addr, sizeof addresses[n]);
        addresses[n++].sin_port = port;
    }

    freeaddrinfo(res);
    return n;
}

int parse_addresses(const char *serveraddr, struct sockaddr_in *addresses, size_t capacity) {
    const char *sep = strrchr(serveraddr, ':');
    if (!sep || sep[1] == '\0') {
        return -1;
    }

    char *end;
    unsigned long port = strtoul(sep + 1, &end, 10);
    if (*end != '\0' || port > 65535) {
        return -1;
    }

    if (sep == serveraddr) {
        TODO("Listen multiple addressess");
        return from_interfaces(htons(port), addresses, capacity);
    }

    char *host = strndup(serveraddr, sep - serveraddr);
    if (!host) {
        return -1;
    }
    int n = from_host(host, htons(port), addresses, capacity);
    free(host);
    return n;
}

int socket_setup_opts(int socket) {
    int opt = 1;
    int ret = setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (ret == -1) {
        perror("setsockopt");
        return -1;
    }
    return 0;
}

int bind_addresses(int socket, struct sockaddr_in *socketaddrs, int n) {
    int bindOne = 0;
    for (int i = 0; i < n; i++) {
        struct sockaddr_in sockaddr = socketaddrs[i];
        int ret = bind(socket, (void *)&sockaddr, sizeof(sockaddr));
        if (ret == -1) {
            fprintf(stderr, "FAILED TO BIND %i address: %s\n", i, strerror(errno));
            continue;
        }
        bindOne = 1;
    }
    if (!bindOne) {
        return -1;
    }
    return 0;
}

void server_accept(int server, int epoll) {
    struct sockaddr_in sockaddr = {0};
    socklen_t socklen = 0;
    while (1) {
        int client = accept4(server, &sockaddr, &socklen, SOCK_NONBLOCK);
        if (client == -1) {
            break;
        }

        struct epoll_event ev = {0};
        ev.data.fd = client;
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        int ret = epoll_ctl(epoll, EPOLL_CTL_ADD, client, &ev);
        if (ret == -1) {
            perror("EPOLL_CTL");
        }
        fprintf(stderr, "Accept client %d\n", client);
    }
};

void server_disconnect_client(int epoll, int client) {
    epoll_ctl(epoll, EPOLL_CTL_DEL, client, NULL);
    close(client);
    fprintf(stderr, "Disconnect client %d\n", client);
}

void server_echo_client(int client) {
    int buf_size = 1024;
    char buf[buf_size];
    while (1) {
        ssize_t read_bytes = read(client, buf, buf_size);
        if (read_bytes <= 0) {
            break;
        }
        ssize_t written_bytes = write(client, buf, read_bytes);
        fprintf(stderr, "Client %d, Write %ld\n", client, written_bytes);
    }
}

/* Simple close() wrapper to use cleanup attribute to automatic resource cleanup on the exit of the scope */
void fd_close(int *pfd) {
    if (pfd) {
        close(*pfd);
    }
}

int main() {
    /*
     * Since  Linux 2.6.27, the type argument serves a second purpose: in addition to specifying a socket type, it
     * may include the bitwise OR of any of the following values, to modify the behavior of socket(): SOCK_NONBLOCK.
     */
    int server [[gnu::cleanup(fd_close)]] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (server == -1) {
        perror("socket");
        return EXIT_FAILURE;
    }
    int ret = socket_setup_opts(server);
    if (ret == -1) {
        return EXIT_FAILURE;
    }

    int max_addresses = 16;
    struct sockaddr_in addresses[max_addresses];
    char *serveraddr = getenv(SERVERADDRVAR);
    if (!serveraddr) {
        serveraddr = SERVERADDRDEFAULT;
    }

    int n_addresses = parse_addresses(serveraddr, (void *)addresses, max_addresses);
    if (n_addresses == -1) {
        return EXIT_FAILURE;
    }

    ret = bind_addresses(server, addresses, n_addresses);
    if (ret == -1) {
        return EXIT_FAILURE;
    }

    ret = listen(server, SERVERBACKLOG);
    if (ret == -1) {
        perror("listen");
        return EXIT_FAILURE;
    }

    int epoll [[gnu::cleanup(fd_close)]] = epoll_create1(0);
    if (epoll == -1) {
        perror("epoll_create1");
        return EXIT_FAILURE;
    }

    struct epoll_event ev = {0};
    ev.data.fd = server;
    ev.events = EPOLLIN | EPOLLET;
    ret = epoll_ctl(epoll, EPOLL_CTL_ADD, server, &ev);
    if (ret == -1) {
        perror("epoll_ctl");
        return EXIT_FAILURE;
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGQUIT);

    ret = sigprocmask(SIG_BLOCK, &mask, NULL);
    if (ret == -1) {
        perror("sigprocmask");
        return EXIT_FAILURE;
    }

    int sigfd [[gnu::cleanup(fd_close)]] = signalfd(-1, &mask, SFD_NONBLOCK);
    if (sigfd == -1) {
        perror("signalfd");
        return EXIT_FAILURE;
    }

    ev.data.fd = sigfd;
    ev.events = EPOLLIN | EPOLLET;
    ret = epoll_ctl(epoll, EPOLL_CTL_ADD, sigfd, &ev);
    if (ret == -1) {
        perror("epoll_ctl");
        return EXIT_FAILURE;
    }

    int exit = 0;
    while (!exit) {
        int max_epoll_events = 1024;
        struct epoll_event events[max_epoll_events];
        int n = epoll_wait(epoll, events, max_epoll_events, -1);

        if (n == -1) {
            perror("epoll_wait");
            return EXIT_FAILURE;
        }

        for (int i = 0; i < n; i++) {
            struct epoll_event ev = events[i];
            int eventfd = ev.data.fd;
            int events = ev.events;
            if (eventfd == server) {
                if (events & EPOLLIN) {
                    server_accept(server, epoll);
                }
                continue;
            }
            if (eventfd == sigfd) {
                exit = 1;
                break;
            }
            if (eventfd != server) {
                if (events & EPOLLRDHUP) {
                    server_disconnect_client(epoll, eventfd);
                }
                if (events & EPOLLIN) {
                    server_echo_client(eventfd);
                }
            }
        }
    }

    return EXIT_SUCCESS;
}
