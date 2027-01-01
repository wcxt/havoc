#include "netinet/in.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "sys/socket.h"
#include "unistd.h"
#include <asm-generic/errno-base.h>
#include <asm-generic/errno.h>
#include <asm-generic/socket.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <sys/poll.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#define MAX_REQUEST_SIZE 65536
#define MAX_REQUEST_HEADERS 64
#define MAX_URI_LENGTH 1024
#define MAX_CLIENTS 64
#define SOCKET_TIMEOUT 5
#define DEFAULT_PORT 8080

typedef struct {
  char *key;
  char *value;
} HttpHeader;

typedef struct {
  HttpHeader entries[MAX_REQUEST_HEADERS];
  int len;
} HttpHeaders;

typedef struct {
  // Start-line
  char *method;
  char *target;
  char *version;

  HttpHeaders headers;
} HttpRequest;

// HTTP status codes used by this server.
typedef enum {
  HTTP_OK = 200,
  HTTP_BAD_REQUEST = 400,
  HTTP_NOT_FOUND = 404,
  HTTP_REQUEST_TIMEOUT = 408,
  HTTP_PAYLOAD_TOO_LARGE = 413,
  HTTP_URI_TOO_LONG = 414,
  HTTP_INTERNAL_SERVER_ERROR = 500,
  HTTP_NOT_IMPLEMENTED = 501,
  HTTP_VERSION_NOT_SUPPORTED = 505,
} HttpStatus;

// Removes string leading and trailing whitespaces.
// Zero-copy version
char *trim(char *s) {
  assert(s != NULL);

  while (*s == ' ') {
    s++;
  }

  int slen = strlen(s);
  while (slen > 0) {
    if (s[slen - 1] == ' ') {
      s[slen - 1] = '\0';
      slen--;
      continue;
    }

    break;
  }

  return s;
}

int http_headers_add(HttpHeaders *http_headers, char *key, char *value) {
  assert(http_headers != NULL);
  assert(key != NULL);
  assert(value != NULL);

  value = trim(value);

  for (int i = 0; i < strlen(key); i++) {
    key[i] = tolower(key[i]);
  }

  if (http_headers->len >= MAX_REQUEST_HEADERS) {
    return -1;
  }

  HttpHeader header = {.key = key, .value = value};
  http_headers->entries[http_headers->len] = header;
  http_headers->len++;

  return 0;
}

char *http_headers_get(HttpHeaders *http_headers, char *key) {
  assert(http_headers != NULL);
  assert(key != NULL);

  // INFO: Maybe try changing to a just array buffer
  // instead of allocating on the heap when duplicating string.
  //
  // Duplicate string so original key won't be modified
  char *key_copy = strdup(key);
  if (key_copy == NULL) {
    return NULL;
  }

  for (int i = 0; i < strlen(key_copy); i++) {
    key_copy[i] = tolower(key_copy[i]);
  }

  for (int i = 0; i < http_headers->len; i++) {
    if (strcmp(http_headers->entries[i].key, key_copy) != 0) {
      continue;
    }

    free(key_copy);
    return http_headers->entries[i].value;
  }

  free(key_copy);
  return NULL;
}

// get_http_code_message returns the RFC 9110 reason phrase for a status code.
char *get_http_code_message(HttpStatus status) {
  switch (status) {
  case HTTP_OK:
    return "OK";
  case HTTP_BAD_REQUEST:
    return "Bad Request";
  case HTTP_NOT_FOUND:
    return "Not Found";
  case HTTP_REQUEST_TIMEOUT:
    return "Request Timeout";
  case HTTP_PAYLOAD_TOO_LARGE:
    return "Payload Too Large";
  case HTTP_URI_TOO_LONG:
    return "URI Too Long";
  case HTTP_INTERNAL_SERVER_ERROR:
    return "Internal Server Error";
  case HTTP_NOT_IMPLEMENTED:
    return "Not Implemented";
  case HTTP_VERSION_NOT_SUPPORTED:
    return "HTTP Version Not Supported";
  }
  return "Unknown";
}

// send_status writes HTTP 1.1 response to fd with specified status code and
// it's message Returns -1 on writing error or 0 on success
int send_status(int fd, HttpStatus status) {
  int n = dprintf(
      fd, "HTTP/1.1 %d %s\r\nConnection: Close\r\nContent-Length: 0\r\n\r\n",
      (int)status, get_http_code_message(status));
  return n < 0 ? -1 : 0;
}

// parse_start_line parses data buffer containing startline fragment.
// It stores the value results in http_request fields
// and validates their correctnessc according to HTTP RFC
// Returns 0 on success and HTTP error code (int) on error
int parse_start_line(char *startline, HttpRequest *http_request) {
  assert(startline != NULL);
  assert(http_request != NULL);

  http_request->method = startline;
  char *space = strstr(startline, " ");
  if (space == NULL) {
    return HTTP_BAD_REQUEST;
  }
  *space = '\0';

  http_request->target = space + 1;
  space = strstr(http_request->target, " ");
  if (space == NULL) {
    return HTTP_BAD_REQUEST;
  }
  *space = '\0';

  http_request->version = space + 1;

  // Validate method (Only HEAD and GET are implemented)
  if (strcmp(http_request->method, "GET") != 0 &&
      strcmp(http_request->method, "HEAD") != 0) {
    return HTTP_NOT_IMPLEMENTED;
  }
  // Validate version (Both HTTP1.0 and 1.1 are supported)
  if (strcmp(http_request->version, "HTTP/1.1") != 0 &&
      strcmp(http_request->version, "HTTP/1.0") != 0) {
    return HTTP_VERSION_NOT_SUPPORTED;
  }
  // Validate path. We support only origin-form
  if (http_request->target[0] != '/') {
    return HTTP_BAD_REQUEST;
  }
  if (strlen(http_request->target) > MAX_URI_LENGTH) {
    return HTTP_URI_TOO_LONG;
  }

  return 0;
}

// parse_headers parses data buffer containing headers fragment
// It stores value results in http_request.headers data structure
// and validates correctness of host header
// Returns 0 on success and HTTP error code (int) on error
int parse_headers(char *headers, HttpRequest *http_request) {
  assert(headers != NULL);
  assert(http_request != NULL);

  while (1) {
    char *crlf = strstr(headers, "\r\n");
    if (crlf == NULL) {
      break;
    }
    *crlf = '\0';

    char *colon = strstr(headers, ":");
    if (colon == NULL) {
      return HTTP_BAD_REQUEST;
    }
    *colon = '\0';
    char *value = colon + 1;

    if (http_headers_add(&http_request->headers, headers, value) < 0) {
      return HTTP_BAD_REQUEST;
    }

    headers = crlf + 2;
  }

  // Host header validation
  // TODO: Check if host header has valid value
  int host_count = 0;
  for (int i = 0; i < http_request->headers.len; i++) {
    if (strcmp(http_request->headers.entries[i].key, "host") == 0) {
      host_count++;
    }
  }

  if (host_count > 1) {
    return HTTP_BAD_REQUEST;
  }
  if (strcmp(http_request->version, "HTTP/1.1") == 0 && host_count == 0) {
    return HTTP_BAD_REQUEST;
  }

  return 0;
}

// get_mimetype returns the content mimetype based on the filename extension.
// Falls back to application/octet-stream for unknown or missing extensions.
char *get_mimetype(char *filename) {
  assert(filename != NULL);

  char *ext = strrchr(filename, '.');
  if (ext == NULL) {
    return "application/octet-stream";
  }

  if (strcmp(ext, ".html") == 0) {
    return "text/html";
  }
  if (strcmp(ext, ".css") == 0) {
    return "text/css";
  }
  if (strcmp(ext, ".js") == 0) {
    return "application/javascript";
  }

  return "application/octet-stream";
}

typedef enum {
  RESOLVE_OK,
  RESOLVE_NOT_FOUND,
  RESOLVE_TOO_LONG,
  RESOLVE_FORBIDDEN,
  RESOLVE_ERROR
} ResolveResult;

// resolve_path resolves joined root_path with target_path into resolved_path.
// Primary job of the function is to resolve path so it maps to filesystem when
// handling client request Function assumes following capacities:
// root_path(PATH_MAX), target_path(MAX_URI_LENGTH), resolved_path(PATH_MAX)
ResolveResult resolve_path(char *root_path, char *target_path,
                           char *resolved_path) {
  char full_path[MAX_URI_LENGTH + PATH_MAX + sizeof("index.html")];
  int n =
      snprintf(full_path, sizeof(full_path), "%s%s", root_path, target_path);

  if (n < 0)
    return RESOLVE_ERROR;
  if (n >= sizeof(full_path))
    return RESOLVE_TOO_LONG;

  // Transform / into index.html
  if (full_path[strlen(full_path) - 1] == '/') {
    strcat(full_path, "index.html");
  }

  if (realpath(full_path, resolved_path) == NULL) {
    return RESOLVE_NOT_FOUND;
  }

  if (strcmp(root_path, "/") == 0) {
    return RESOLVE_OK;
  }

  // Check if resolved_path is within root_path
  if (strncmp(resolved_path, root_path, strlen(root_path)) != 0 ||
      (resolved_path[strlen(root_path)] != '\0' &&
       resolved_path[strlen(root_path)] != '/')) {
    return RESOLVE_FORBIDDEN;
  }

  return RESOLVE_OK;
}

void handle_request(int fd, HttpRequest *http_request, char *dir_path) {
  char *rest = strpbrk(http_request->target, "?#");
  if (rest != NULL) {
    *rest = '\0';
  }

  char actualpath[PATH_MAX];
  ResolveResult result =
      resolve_path(dir_path, http_request->target, actualpath);
  if (result != RESOLVE_OK) {
    switch (result) {
    case RESOLVE_OK:
      break;
    case RESOLVE_NOT_FOUND:
    case RESOLVE_FORBIDDEN:
      send_status(fd, HTTP_NOT_FOUND);
      break;
    case RESOLVE_TOO_LONG:
      fprintf(stderr, "resolve_path: exceeded full_path size");
      send_status(fd, HTTP_INTERNAL_SERVER_ERROR);
      break;
    case RESOLVE_ERROR:
      perror("resolve_path");
      send_status(fd, HTTP_INTERNAL_SERVER_ERROR);
      break;
    }
    return;
  }

  int rfd = open(actualpath, O_RDONLY);
  if (rfd < 0) {
    perror("open");
    send_status(fd, HTTP_INTERNAL_SERVER_ERROR);
    return;
  }

  // Get content length from stats
  struct stat st;
  int ret = fstat(rfd, &st);
  if (ret < 0) {
    perror("fstat");
    close(rfd);
    send_status(fd, HTTP_INTERNAL_SERVER_ERROR);
    return;
  }

  // Only regular files are sendable
  if (!S_ISREG(st.st_mode)) {
    close(rfd);
    send_status(fd, HTTP_NOT_FOUND);
    return;
  }

  // Get mimetype
  char *mimetype = get_mimetype(actualpath);

  // Send initial response data (startline + headers)
  dprintf(fd,
          "HTTP/1.1 %d %s\r\nContent-Length: %ld\r\nContent-Type: %s; "
          "charset=utf-8\r\nConnection: Close\r\n\r\n",
          (int)HTTP_OK, get_http_code_message(HTTP_OK), st.st_size, mimetype);

  if (strcmp(http_request->method, "HEAD") == 0) {
    close(rfd);
    return;
  }

  long offset = 0;
  while (offset < st.st_size) {
    int bytes_written = sendfile(fd, rfd, &offset, st.st_size - offset);
    if (bytes_written <= 0) {
      if (bytes_written < 0 && errno == EINTR) {
        continue;
      }
      if (bytes_written < 0 && errno == EAGAIN) {
        continue;
      }
      if (bytes_written < 0) {
        perror("sendfile");
      }
      break;
    }
  }

  close(rfd);
}

typedef enum {
  READ_OK,
  READ_GONE,
  READ_TIMEOUT,
  READ_TOO_LARGE,
  READ_IO_ERROR,
} ReadResult;

// read request reads data from fd to the buffer of specified
// capacity and writes length of read data to the len pointer.
// read request also append null byte to buffer.
// It reads data until either \r\n\r\n terminator.
// It will also return error when capacity was excedded.
//
// Additionally read_request can fail on either timeoout from read operation
// Or reading request after the deadline has been exceeded
ReadResult read_request(int fd, char *buffer, int cap, int *len) {
  time_t deadline = time(NULL);
  deadline += 8;
  time_t read_deadline = time(NULL);
  read_deadline += SOCKET_TIMEOUT;

  int read_bytes = 0;
  while (1) {

    if (read_bytes >= cap - 1) {
      return READ_TOO_LARGE;
    }

    time_t current = time(NULL);
    double diff = difftime(deadline, current);
    if (diff <= 0) {
      return READ_TIMEOUT;
    }

    ssize_t n = read(fd, buffer + read_bytes, cap - read_bytes - 1);
    if (n == 0) {
      // Client send FIN packet prematurely
      return READ_GONE;
    }
    if (n < 0) {
      if (errno == ECONNRESET) {
        return READ_GONE;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        current = time(NULL);
        diff = difftime(read_deadline, current);
        if (diff <= 0) {
          return READ_TIMEOUT;
        }
        continue;
      }
      if (errno == EINTR) {
        continue;
      }
      return READ_IO_ERROR;
    }
    read_deadline = time(NULL);
    read_deadline += SOCKET_TIMEOUT;

    int prev = read_bytes;
    read_bytes += n;
    buffer[read_bytes] = '\0';

    // prevents issue where separator would be split between different reads
    int from = prev > 3 ? prev - 3 : 0;
    char *end = strstr(buffer + from, "\r\n\r\n");
    if (end != NULL) {
      *len = read_bytes;
      break;
    }
  }

  return READ_OK;
}

// Logic for how to handle incoming client
void handle_client(int cfd, char *dir_path) {
  char req_buf[MAX_REQUEST_SIZE];
  int req_len = 0;

  HttpRequest http_request = {
      .method = NULL, .target = NULL, .version = NULL, .headers.len = 0};

  ReadResult result = read_request(cfd, req_buf, MAX_REQUEST_SIZE, &req_len);
  if (result != READ_OK) {
    switch (result) {
    case READ_OK:
      break;
    case READ_GONE:
      break;
    case READ_TOO_LARGE:
      send_status(cfd, HTTP_PAYLOAD_TOO_LARGE);
      break;
    case READ_TIMEOUT:
      send_status(cfd, HTTP_REQUEST_TIMEOUT);
      break;
    case READ_IO_ERROR:
      perror("read");
      break;
    };

    close(cfd);
    return;
  }

  // Full request buffer ready cut at
  char *startline_end = strstr(req_buf, "\r\n");
  if (startline_end == NULL) {
    send_status(cfd, HTTP_BAD_REQUEST);
    close(cfd);
    return;
  }
  *startline_end = '\0';
  // Startline becomes cut by inserting \0 at \r\n

  int ret = parse_start_line(req_buf, &http_request);
  if (ret > 0) {
    send_status(cfd, (HttpStatus)ret);
    close(cfd);
    return;
  }
  // Parse startline results into http requests

  char *headers_start = startline_end + 2;
  char *headers_end = strstr(headers_start, "\r\n\r\n");

  if (headers_end != NULL) {
    headers_end += 2;
  } else if (headers_start[1] == '\n' && headers_start[0] == '\r') {
    headers_end = headers_start;
  } else {
    send_status(cfd, HTTP_INTERNAL_SERVER_ERROR);
    close(cfd);
    return;
  }
  *headers_end = '\0';

  ret = parse_headers(headers_start, &http_request);
  if (ret > 0) {
    send_status(cfd, (HttpStatus)ret);
    close(cfd);
    return;
  }

  handle_request(cfd, &http_request, dir_path);
  close(cfd);
  return;
}

int main(int argc, char *argv[]) {
  signal(SIGPIPE, SIG_IGN);

  long int port = -1;
  char directory[PATH_MAX];
  directory[0] = '\0';

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) {
      if (port != -1) {
        fprintf(stderr, "duplicate -p / --port flag\n");
        return EXIT_FAILURE;
      }

      if (argc == i + 1) {
        fprintf(stderr, "missing value for flag -p / --port\n");
        return EXIT_FAILURE;
      }
      i++;

      char *endptr;
      errno = 0;
      long int new_port = strtol(argv[i], &endptr, 10);
      if (endptr == argv[i] || *endptr != '\0') {
        fprintf(stderr, "flag -p / --port value is not a valid digit\n");
        return EXIT_FAILURE;
      }
      if (errno != 0) {
        perror("flag -p / --port value conversion");
        return EXIT_FAILURE;
      }
      if (new_port < 0 || new_port > 65535) {
        fprintf(stderr, "flag -p / --port value is out of range\n");
        return EXIT_FAILURE;
      }
      port = new_port;
      continue;
    }
    if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--directory") == 0) {
      if (directory[0] != '\0') {
        fprintf(stderr, "duplicate -d / --directory flag\n");
        return EXIT_FAILURE;
      }

      if (argc == i + 1) {
        fprintf(stderr, "missing value for flag -d / --directory\n");
        return EXIT_FAILURE;
      }
      i++;

      char temp_path[PATH_MAX];
      if (realpath(argv[i], temp_path) == NULL) {
        perror("flag -d / --directory value");
        return EXIT_FAILURE;
      }

      struct stat sb;
      int ret = stat(temp_path, &sb);
      if (ret < 0) {
        perror("flag -d / --directory value");
        return EXIT_FAILURE;
      }
      if (!S_ISDIR(sb.st_mode)) {
        fprintf(stderr, "flag -d / --directory value is not a directory\n");
        return EXIT_FAILURE;
      }

      snprintf(directory, sizeof(directory), "%s", temp_path);
      continue;
    }
    if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      printf("\033[1mUsage:\033[0m %s -d <directory> [-p <port>]\n"
             "\n"
             "A simple HTTP server that serves static files from a "
             "directory.\n"
             "\n"
             "\033[1mOptions:\033[0m\n"
             "  -d, --directory <path>  Directory to serve files from "
             "(required).\n"
             "  -p, --port <port>       TCP port to listen on, 0-65535 "
             "(default: 8080).\n"
             "  -h, --help              Show this help message and exit.\n",
             argv[0]);
      return EXIT_SUCCESS;
    }
    fprintf(stderr, "unknown argument / flag: %s\n", argv[i]);
    return EXIT_FAILURE;
  }

  if (port == -1) {
    port = DEFAULT_PORT;
  }
  if (directory[0] == '\0') {
    fprintf(stderr, "flag -d / --directory is required\n");
    return EXIT_FAILURE;
  }

  // Opens an endpoint/file descriptor for communication.
  // 0 chooses TCP protocol automatically
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    perror("socket");
    return EXIT_FAILURE;
  }

  // Make nonblocking socket for nonblocking accept
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

  int opt = 1;
  int ret = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  if (ret < 0) {
    perror("setsockopt");
    close(fd);
    return EXIT_FAILURE;
  }

  // man 7 ip for info
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};

  ret = bind(fd, (const struct sockaddr *)&addr, sizeof(addr));
  if (ret < 0) {
    perror("bind");
    close(fd);
    return EXIT_FAILURE;
  }

  printf("PID: %d | Socket FD: %d\n", getpid(), fd);

  ret = listen(fd, SOMAXCONN);
  if (ret < 0) {
    perror("listen");
    close(fd);
    return EXIT_FAILURE;
  }

  // Create pollfds array with server fd
  struct pollfd fds[MAX_CLIENTS + 1];
  fds[0].fd = fd;
  fds[0].events = POLLIN;
  int clients_len = 0;

  while (1) {
    // rebuild fds array
    int new_clients_len = 0;
    for (int i = 1; i < clients_len + 1; i++) {
      if (fds[i].fd == -1) {
        continue;
      }
      new_clients_len += 1;
      fds[new_clients_len] = fds[i];
    }
    clients_len = new_clients_len;

    // check if we can accept clients
    if (clients_len >= MAX_CLIENTS) {
      fds[0].events = 0;
    } else {
      fds[0].events = POLLIN;
    }
    printf("%d\n", new_clients_len);

    ret = poll(fds, clients_len + 1, -1);
    if (ret < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      perror("poll");
      break;
    }

    // Check for errors on server (should not happen)
    if (fds[0].revents & (POLLERR | POLLHUP)) {
      close(fds[0].fd);
      fds[0].fd = -1;
      fprintf(stderr, "poll server fd error: %d\n", fds[0].revents);
      break;
    }

    // Check for errors on clients
    for (int i = 1; i < clients_len + 1; i++) {
      if (fds[i].revents & (POLLERR | POLLHUP)) {
        close(fds[i].fd);
        fds[i].fd = -1;
      } else if (fds[i].revents & POLLNVAL) {
        // Should not happen (programmer error)
        fprintf(stderr, "poll fd: %d is already closed\n", fds[i].fd);
        fds[i].fd = -1;
      }
    }

    if (fds[0].revents & POLLIN) {
      int client_fd = accept(fds[0].fd, NULL, NULL);
      if (client_fd < 0) {
        if (errno == ECONNABORTED || errno == EINTR || errno == EAGAIN ||
            errno == EWOULDBLOCK) {
          continue;
        }
        // Resource exhaustation
        if (errno == EMFILE || errno == ENFILE || errno == ENOMEM ||
            errno == ENOBUFS) {
          perror("accept");
          sleep(1);
          continue;
        }
        perror("accept");
        close(fd);
        return EXIT_FAILURE;
      }

      fcntl(client_fd, F_SETFL, fcntl(client_fd, F_GETFL, 0) | O_NONBLOCK);

      clients_len += 1;
      fds[clients_len].fd = client_fd;
      fds[clients_len].events = 0;
      if (clients_len >= MAX_CLIENTS) {
        fds[0].events = 0;
      }
    }
  }

  // Cleanup non-closed poll fds
  for (int i = 0; i < clients_len + 1; i++) {
    if (fds[i].fd != -1)
      close(fds[i].fd);
  }

  return EXIT_FAILURE;
  // Basic TCP accept loopq
  // accept -> read data -> process data -> close connection
  // while (1) {
  //   int cfd = accept(fd, NULL, NULL);
  //   if (cfd < 0) {
  //     // Aborted by client or interrupted by signal or non-blocking
  //     if (errno == ECONNABORTED || errno == EINTR || errno == EAGAIN ||
  //         errno == EWOULDBLOCK) {
  //       continue;
  //     }
  //     // Resource exhaustation
  //     if (errno == EMFILE || errno == ENFILE || errno == ENOMEM ||
  //         errno == ENOBUFS) {
  //       perror("accept");
  //       sleep(1);
  //       continue;
  //     }
  //     perror("accept");
  //     break;
  //   }
  //   fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL, 0) | O_NONBLOCK);
  //
  //   handle_client(cfd, directory);
  // }
}
