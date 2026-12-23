/*
 * hook_server.c - a test publish hook for scripts/test-e2e.sh.
 *
 * An HTTP server on 127.0.0.1 that writes every request it gets to stdout and answers
 * with the status in a file, read again for each request, so a scenario can change the
 * answer while the relay runs. Each request gets its own thread, so one that hangs does
 * not hold up the next. The word "hang" in the file means: take the request and never
 * answer; "wait" means: answer with whatever the file says once it no longer says "wait",
 * so a scenario can act while a question is pending.
 *
 *   hook_server --port 24300 --answer-file /tmp/answer
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *g_answer_file;

static void read_answer(char *out, size_t out_sz) {
    out[0] = '\0';
    FILE *f = fopen(g_answer_file, "r");
    if (!f) return;
    if (fgets(out, (int)out_sz, f)) out[strcspn(out, "\r\n")] = '\0';
    fclose(f);
}

/* Reads one request with a Content-Length body into buf. */
static void read_request(int fd, char *buf, size_t buf_sz) {
    size_t used = 0;
    size_t want = buf_sz - 1;
    buf[0] = '\0';
    while (used < want) {
        ssize_t n = recv(fd, buf + used, want - used, 0);
        if (n <= 0) return;
        used += (size_t)n;
        buf[used] = '\0';
        char *body = strstr(buf, "\r\n\r\n");
        char *length = strstr(buf, "Content-Length: ");
        if (!body) continue;
        size_t total = (size_t)(body + 4 - buf) + (length ? (size_t)atoi(length + 16) : 0);
        if (total < want) want = total;
    }
}

static void *serve(void *arg) {
    int fd = (int)(long)arg;
    char request[16384], answer[32], reply[256];
    read_request(fd, request, sizeof request);
    read_answer(answer, sizeof answer);
    const char *body = strstr(request, "\r\n\r\n");
    printf("hook_server: answer=%s request=%.*s body=%s\n", answer, (int)strcspn(request, "\r\n"),
           request, body ? body + 4 : "");
    fflush(stdout);
    /* At most 10 s, which is past every deadline of the relay's. An empty read is the
     * file being rewritten. */
    for (int i = 0; i < 500 && (!answer[0] || strcmp(answer, "wait") == 0); ++i) {
        usleep(20000);
        read_answer(answer, sizeof answer);
    }
    if (strcmp(answer, "hang") == 0) {
        while (recv(fd, request, sizeof request, 0) > 0)
            ;
    } else {
        int n = snprintf(reply, sizeof reply,
                         "HTTP/1.1 %s Answer\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                         answer);
        if (send(fd, reply, (size_t)n, MSG_NOSIGNAL) != n) perror("hook_server: send");
    }
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    int port = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--port")) port = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "--answer-file")) g_answer_file = argv[i + 1];
    }
    if (port <= 0 || !g_answer_file) {
        fprintf(stderr, "usage: hook_server --port PORT --answer-file FILE\n");
        return 2;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (srv < 0 || bind(srv, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(srv, 16) != 0) {
        perror("hook_server");
        return 2;
    }
    for (;;) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;
        pthread_t tid;
        if (pthread_create(&tid, NULL, serve, (void *)(long)fd) != 0) {
            close(fd);
            continue;
        }
        pthread_detach(tid);
    }
}
