#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/socket.h>
#include <sys/queue.h>
#include <time.h>
#include <unistd.h>
#include "../aesd-char-driver/aesd_ioctl.h"

#ifndef USE_AESD_CHAR_DEVICE
#define USE_AESD_CHAR_DEVICE 1
#endif

#if USE_AESD_CHAR_DEVICE
#define DATA_PATH "/dev/aesdchar"
#else
#define DATA_PATH "/var/tmp/aesdsocketdata"
#endif

#define SERVER_PORT 9000
#define TIMER_INTERVAL_SECONDS 10
#define TIME_FORMAT "%a, %d %b %Y %H:%M:%S %z"

int s_fd = -1;
FILE *file = NULL;
int data_fd = -1;
volatile sig_atomic_t stop_requested = 0;
int timer_stop = 0;

static int data_open(void)
{
    if (data_fd >= 0) return 0;
    #if USE_AESD_CHAR_DEVICE
        data_fd = open(DATA_PATH, O_RDWR);
    #else
        data_fd = open(DATA_PATH, O_RDWR | O_CREAT | O_APPEND, 0644);
    #endif
    if (data_fd < 0) {
        syslog(LOG_ERR, "open %s: %s", DATA_PATH, strerror(errno));
        return -1;
    }
    return 0;
}

pthread_mutex_t file_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t client_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t timer_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t timer_cond = PTHREAD_COND_INITIALIZER;

struct client {
    int fd;
    pthread_t thread;
    int done;
    char ip[INET_ADDRSTRLEN];
    SLIST_ENTRY(client) next;
};

SLIST_HEAD(client_head, client);
struct client_head clients = SLIST_HEAD_INITIALIZER(clients);

void start_daemon()
{
    pid_t pid;
    pid = fork();
    if (pid < 0) exit(1);
    if (pid > 0) exit(0);
    if (setsid() < 0) exit(1);
}

void handle_signal(int s)
{
    (void)s;
    syslog(LOG_INFO, "Caught signal, exiting");
    stop_requested = 1;
}

int install_signals()
{
    struct sigaction action;

    memset(&action, 0, sizeof action);
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGINT, &action, NULL) != 0)
        return -1;
    if (sigaction(SIGTERM, &action, NULL) != 0)
        return -1;

    return 0;
}

int append(char **pkt, size_t *len, size_t *cap, char byte)
{
    if (*len == *cap) {
        size_t new_cap;

        if (*cap == 0) {
            new_cap = 256;
        } else {
            if (*cap > SIZE_MAX / 2) {
                errno = EOVERFLOW;
                return -1;
            }
            new_cap = *cap * 2;
        }

        char *new_pkt = realloc(*pkt, new_cap);
        if (new_pkt == NULL)
            return -1;

        *pkt = new_pkt;
        *cap = new_cap;
    }

    (*pkt)[(*len)++] = byte;
    return 0;
}

int send_chunk(int fd, const char *data, size_t len)
{
    while (len > 0)
    {
        ssize_t sent = send(fd, data, len, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (sent == 0) return -1;
        data += sent;
        len -= (size_t)sent;
    }
    return 0;
}

/*
int send_file(int fd, FILE *file)
{
    char buf[4096];
    size_t bytes_read;

    if (fflush(file) != 0) return -1;
    if (fseek(file, 0, SEEK_SET) != 0) return -1;

    while ((bytes_read = fread(buf, 1, sizeof(buf), file)) > 0)
    {
        if(send_chunk(fd, buf, bytes_read) != 0) return -1;
    }

    if (ferror(file)) return -1;
    if (fseek(file, 0, SEEK_END) != 0) return -1;
    return 0;
}*/

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_data(int client_fd, int from_current)
{
    char buf[4096];
    ssize_t n;

    if (!from_current && lseek(data_fd, 0, SEEK_SET) < 0) return -1;

    for (;;) {
        n = read(data_fd, buf, sizeof buf);
        if (n > 0 ) {
            if (send_chunk(client_fd, buf, (size_t)n) != 0) return -1;
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        return -1;
    }
    
    #if !USE_AESD_CHAR_DEVICE
        if(lseek(data_fd, 0, SEEK_END) < 0) return -1;
    #endif
    
    return 0;
}

/*
 * Returns:
 *   1  -> packet is a valid AESDCHAR_IOCSEEKTO:X,Y command
 *   0  -> packet is an ordinary string
 *  -1  -> packet has the command prefix but is malformed
 */
static int is_seek_cmd(const char *pkt, size_t len,
                       uint32_t *write_cmd, uint32_t *write_offset)
{
    static const char prefix[] = "AESDCHAR_IOCSEEKTO:";
    const size_t prefix_len = sizeof(prefix) - 1;
    char line[64];
    char *p;
    char *end;
    uintmax_t x;
    uintmax_t y;

    if (len < prefix_len || memcmp(pkt, prefix, prefix_len) != 0)
        return 0;

    if (len >= sizeof(line))
        return -1;

    memcpy(line, pkt, len);
    line[len] = '\0';

    p = line + prefix_len;
    if (!isdigit((unsigned char)*p))
        return -1;

    errno = 0;
    x = strtoumax(p, &end, 10);
    if (errno != 0 || end == p || *end != ',')
        return -1;

    p = end + 1;
    if (!isdigit((unsigned char)*p))
        return -1;

    errno = 0;
    y = strtoumax(p, &end, 10);
    if (errno != 0 || end == p || x > UINT32_MAX || y > UINT32_MAX)
        return -1;

    while (*end != '\0') {
        if (!isspace((unsigned char)*end))
            return -1;
        end++;
    }

    *write_cmd = (uint32_t)x;
    *write_offset = (uint32_t)y;
    return 1;
}

static int seek_packet(int client_fd, const char *pkt, size_t len)
{
    uint32_t write_cmd;
    uint32_t write_offset;
    struct aesd_seekto seekto;
    int is_seek;
    int rc = 0;

    is_seek = is_seek_cmd(pkt, len, &write_cmd, &write_offset);
    if (is_seek <= 0)
        return is_seek;

    seekto.write_cmd = write_cmd;
    seekto.write_cmd_offset = write_offset;

    pthread_mutex_lock(&file_mutex);

    if (data_open() != 0) {
        rc = -1;
    } else if (ioctl(data_fd, AESDCHAR_IOCSEEKTO, &seekto) != 0) {
        syslog(LOG_ERR, "ioctl AESDCHAR_IOCSEEKTO(%u,%u): %s",
               (unsigned int)write_cmd, (unsigned int)write_offset,
               strerror(errno));
        rc = -1;
    } else if (send_data(client_fd, 1) != 0) {
        syslog(LOG_ERR, "send_data: %s", strerror(errno));
        rc = -1;
    }

    pthread_mutex_unlock(&file_mutex);
    return (rc == 0) ? 1 : -1;
}

int write_packet(int fd, char *pkt, size_t len)
{
    int rc = 0;

    pthread_mutex_lock(&file_mutex);

    if (data_open() != 0) {
        rc = -1;
    } else if (write_all(data_fd, pkt, len) != 0) {
        syslog(LOG_ERR, "write: %s", strerror(errno));
        rc = -1;
    } else if (send_data(fd, 0) != 0) {
        syslog(LOG_ERR, "send_data: %s", strerror(errno));
        rc = -1;
    }

    pthread_mutex_unlock(&file_mutex);
    return rc;
}

int handle_client(int fd)
{
    char buf[4096];
    char *pkt = NULL;
    size_t pkt_len = 0;
    size_t cap = 0;
    int rc = 0;

    for(;;)
    {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n == 0) break;
        if (n < 0)
        {
            if (errno == EINTR)
            {
                if (stop_requested) break;
                continue;
            }
            syslog(LOG_ERR, "recv: %s", strerror(errno));
            rc = -1;
            break;
        }

        for (ssize_t i = 0; i < n; i++)
        {
            if(append(&pkt, &pkt_len, &cap, buf[i]) < 0) {
                syslog(LOG_ERR, "append: %s", strerror(errno));
                rc = -1;
                break;
            }

            if (buf[i] == '\n')
            {
                int seek_rc = seek_packet(fd, pkt, pkt_len);

                if (seek_rc < 0)
                {
                    rc = -1;
                    break;
                }

                if (seek_rc == 0 && write_packet(fd, pkt, pkt_len) != 0)
                {
                    rc = -1;
                    break;
                }

                pkt_len = 0;
            }
        }

        if (rc != 0) break;
    }

    free(pkt);
    return rc;
}

void *client_thread(void *arg)
{
    struct client *c = arg;

    if (handle_client(c->fd) != 0)
        syslog(LOG_INFO, "Client connection ended with an error");

    pthread_mutex_lock(&client_mutex);
    close(c->fd);
    c->fd = -1;
    c->done = 1;
    pthread_mutex_unlock(&client_mutex);

    syslog(LOG_INFO, "Closed connection from %s", c->ip);
    return NULL;
}

int add_client(int fd, struct sockaddr_in *addr)
{
    struct client *c = calloc(1, sizeof *c);
    int err;

    if (c == NULL)
        return -1;

    c->fd = fd;
    c->done = 0;
    if (inet_ntop(AF_INET, &addr->sin_addr, c->ip, sizeof c->ip) == NULL)
        strcpy(c->ip, "unknown");

    syslog(LOG_INFO, "Accepted connection from %s", c->ip);

    pthread_mutex_lock(&client_mutex);
    SLIST_INSERT_HEAD(&clients, c, next);
    err = pthread_create(&c->thread, NULL, client_thread, c);
    if (err != 0) {
        SLIST_REMOVE(&clients, c, client, next);
        pthread_mutex_unlock(&client_mutex);
        free(c);
        errno = err;
        return -1;
    }
    pthread_mutex_unlock(&client_mutex);

    return 0;
}

void reap_clients()
{
    struct client *c;
    struct client *tmp;
    struct client_head finished;

    SLIST_INIT(&finished);

    pthread_mutex_lock(&client_mutex);
    for (c = SLIST_FIRST(&clients); c != NULL; c = tmp) {
        tmp = SLIST_NEXT(c, next);
        if (c->done) {
            SLIST_REMOVE(&clients, c, client, next);
            SLIST_INSERT_HEAD(&finished, c, next);
        }
    }
    pthread_mutex_unlock(&client_mutex);

    for (c = SLIST_FIRST(&finished); c != NULL; c = tmp) {
        tmp = SLIST_NEXT(c, next);
        SLIST_REMOVE(&finished, c, client, next);
        pthread_join(c->thread, NULL);
        free(c);
    }
}

void stop_clients()
{
    struct client *c;
    struct client *tmp;
    struct client_head remaining;

    SLIST_INIT(&remaining);

    pthread_mutex_lock(&client_mutex);
    for (c = SLIST_FIRST(&clients); c != NULL; c = tmp) {
        tmp = SLIST_NEXT(c, next);
        if (c->fd >= 0)
            shutdown(c->fd, SHUT_RDWR);
        SLIST_REMOVE(&clients, c, client, next);
        SLIST_INSERT_HEAD(&remaining, c, next);
    }
    pthread_mutex_unlock(&client_mutex);

    for (c = SLIST_FIRST(&remaining); c != NULL; c = tmp) {
        tmp = SLIST_NEXT(c, next);
        SLIST_REMOVE(&remaining, c, client, next);
        pthread_join(c->thread, NULL);
        free(c);
    }
}

int append_timestamp()
{
    time_t now;
    struct tm current;
    char date[128];
    char line[160];
    int len;
    int rc = 0;

    now = time(NULL);
    if (now == (time_t)-1)
        return -1;
    if (localtime_r(&now, &current) == NULL)
        return -1;
    if (strftime(date, sizeof date, TIME_FORMAT, &current) == 0) {
        errno = EINVAL;
        return -1;
    }

    len = snprintf(line, sizeof line, "timestamp:%s\n", date);
    if (len < 0 || (size_t)len >= sizeof line) {
        errno = EOVERFLOW;
        return -1;
    }

    pthread_mutex_lock(&file_mutex);

    if (fwrite(line, 1, (size_t)len, file) != (size_t)len || fflush(file) != 0)
        rc = -1;

    clearerr(file);
    if (fseek(file, 0, SEEK_END) != 0)
        rc = -1;

    pthread_mutex_unlock(&file_mutex);
    return rc;
}

void *timer_thread(void *arg)
{
    (void)arg;

    pthread_mutex_lock(&timer_mutex);

    while (!timer_stop) {
        struct timespec deadline;
        int result;

        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            syslog(LOG_ERR, "clock_gettime: %s", strerror(errno));
            break;
        }
        deadline.tv_sec += TIMER_INTERVAL_SECONDS;

        result = 0;
        while (!timer_stop && result != ETIMEDOUT) {
            result = pthread_cond_timedwait(&timer_cond, &timer_mutex, &deadline);
            if (result != 0 && result != ETIMEDOUT) {
                syslog(LOG_ERR, "pthread_cond_timedwait: %s", strerror(result));
                timer_stop = 1;
            }
        }

        if (timer_stop)
            break;

        pthread_mutex_unlock(&timer_mutex);
        if (append_timestamp() != 0)
            syslog(LOG_ERR, "append_timestamp: %s", strerror(errno));
        pthread_mutex_lock(&timer_mutex);
    }

    pthread_mutex_unlock(&timer_mutex);
    return NULL;
}

void stop_timer(pthread_t tid)
{
    pthread_mutex_lock(&timer_mutex);
    timer_stop = 1;
    pthread_cond_signal(&timer_cond);
    pthread_mutex_unlock(&timer_mutex);

    pthread_join(tid, NULL);
}

int create_socket()
{
    int fd;
    int reuse = 1;
    struct sockaddr_in address;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) != 0) {
        close(fd);
        return -1;
    }

    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(SERVER_PORT);

    if (bind(fd, (struct sockaddr *)&address, sizeof address) != 0) {
        close(fd);
        return -1;
    }

    if (listen(fd, 10) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

int main(int argc, char *argv[])
{
    int daemon = 0;
    #if !USE_AESD_CHAR_DEVICE
        pthread_t timer_tid;
    #endif
    int err;
    struct pollfd pfd;

    openlog(argv[0], LOG_PID, LOG_DAEMON);

    if (argc == 2 && strcmp(argv[1], "-d") == 0)
    {
        daemon = 1;
    } else if (argc != 1) {
        syslog(LOG_ERR, "Usage: %s [-d]", argv[0]);
        closelog();
        return -1;
    }

    if (daemon) start_daemon();

    if (install_signals() != 0) {
        syslog(LOG_ERR, "sigaction: %s", strerror(errno));
        closelog();
        return -1;
    }

    s_fd = create_socket();
    if (s_fd < 0) {
        syslog(LOG_ERR, "create_socket: %s", strerror(errno));
        closelog();
        return -1;
    }

    /*
    file = fopen(DATA_PATH, "a+");
    if (file == NULL) {
        syslog(LOG_ERR, "fopen: %s", strerror(errno));
        close(s_fd);
        closelog();
        return -1;
    }*/

    #if !USE_AESD_CHAR_DEVICE
        err = pthread_create(&timer_tid, NULL, timer_thread, NULL);
        if (err != 0) {
            syslog(LOG_ERR, "pthread_create timer: %s", strerror(err));
            close(s_fd);
            closelog();
            return -1;
        }
    #endif 
    pfd.fd = s_fd;
    pfd.events = POLLIN;

    while (!stop_requested) {
        struct sockaddr_in c_addr;
        socklen_t addr_len;

        pfd.revents = 0;
        err = poll(&pfd, 1, 500);

        if (stop_requested)
            break;

        if (err < 0) {
            if (errno == EINTR)
                continue;
            syslog(LOG_ERR, "poll: %s", strerror(errno));
            break;
        }

        if (err == 0) {
            reap_clients();
            continue;
        }

        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            syslog(LOG_ERR, "poll: listening socket error");
            break;
        }

        if (pfd.revents & POLLIN) {
            addr_len = sizeof c_addr;
            int c_fd = accept(s_fd, (struct sockaddr *)&c_addr, &addr_len);
            if (c_fd < 0) {
                if (errno == EINTR)
                    continue;
                if (!stop_requested)
                    syslog(LOG_ERR, "accept: %s", strerror(errno));
            } else if (add_client(c_fd, &c_addr) != 0) {
                syslog(LOG_ERR, "add_client: %s", strerror(errno));
                close(c_fd);
            }
        }

        reap_clients();
    }

    close(s_fd);
    s_fd = -1;

    stop_clients();
    #if !USE_AESD_CHAR_DEVICE
        stop_timer(timer_tid);
    #endif
    pthread_mutex_lock(&file_mutex);
    if (data_fd >= 0) {
        close(data_fd);
        data_fd = -1; 
    }
    pthread_mutex_unlock(&file_mutex);


    #if !USE_AESD_CHAR_DEVICE
        if (remove(DATA_PATH) != 0 && errno != ENOENT)
            syslog(LOG_ERR, "remove: %s", strerror(errno));
    #endif

    syslog(LOG_INFO, "Server exiting");
    closelog();
    return 0;
}
