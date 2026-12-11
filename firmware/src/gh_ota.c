/*
 * Firmware updates from the project's GitHub releases.
 *
 * github.com/<repo>/releases/latest redirects to .../releases/tag/<tag>,
 * which names the newest release without the JSON API. The release asset
 * firmware.bin (the common application image CI attaches to v* tags) is then
 * fetched through its redirect to the asset host, staged in the PSRAM
 * update buffer, checked and installed like any other OTA image.
 *
 * HTTPS runs mbedTLS directly over a socket with the two root CAs these
 * hosts chain to (USERTrust RSA for github.com, ISRG Root X1 for the asset
 * host) and the one cipher suite both serve. The TLS and HTTP state lives
 * at the end of the claimed staging buffer: SRAM has no room for it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/crc.h>

#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include "fw_install.h"
#include "gh_ota.h"
#include "webui.h"

LOG_MODULE_REGISTER(gh_ota, LOG_LEVEL_INF);

#define REPO          "will-tm/blikachu-pocket"
#define ASSET         "firmware.bin"
#define MAX_REDIRECTS 4
#define HEADER_MAX    8192
#define URL_MAX       2048
#define RX_TIMEOUT_MS 20000
/* The asset host resets a transfer after about a minute, which at the
 * link's ~35 KB/s is shorter than an image download: resume with Range. */
#define MAX_RESUMES   8

static const uint8_t ca_usertrust_rsa[] = {
#include "usertrust_rsa.der.inc"
};
static const uint8_t ca_isrg_root_x1[] = {
#include "isrg_root_x1.der.inc"
};

static const int ciphersuites[] = {
	MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
	0,
};

/* Lives at the end of the staging buffer. */
struct scratch {
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_x509_crt ca;
	int fd;
	char host[128];
	char url[URL_MAX];
	char header[HEADER_MAX + 1];
};

struct response {
	int status;
	size_t length; /* whole body size, or SIZE_MAX if unknown */
	const char *location;
};

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
	int rc = zsock_send(*(int *)ctx, buf, len, 0);

	return rc < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : rc;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
	int rc = zsock_recv(*(int *)ctx, buf, len, 0);

	if (rc < 0) {
		LOG_WRN("recv: errno %d", errno);
		return errno == EAGAIN ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
	}
	return rc;
}

static void tls_close(struct scratch *s)
{
	if (s->fd >= 0) {
		(void)mbedtls_ssl_close_notify(&s->ssl);
		zsock_close(s->fd);
		s->fd = -1;
	}
	mbedtls_ssl_free(&s->ssl);
	mbedtls_ssl_config_free(&s->conf);
}

static int tls_open(struct scratch *s, const char *host)
{
	struct zsock_addrinfo hints = {
		.ai_family = NET_AF_INET,
		.ai_socktype = NET_SOCK_STREAM,
	};
	struct zsock_addrinfo *ai;
	struct zsock_timeval tv = {.tv_sec = RX_TIMEOUT_MS / 1000};
	int rc;

	mbedtls_ssl_init(&s->ssl);
	mbedtls_ssl_config_init(&s->conf);
	s->fd = -1;

	rc = zsock_getaddrinfo(host, "443", &hints, &ai);
	if (rc) {
		LOG_WRN("resolve %s: %d", host, rc);
		return -EHOSTUNREACH;
	}
	s->fd = zsock_socket(ai->ai_family, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (s->fd >= 0) {
		(void)zsock_setsockopt(s->fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv, sizeof(tv));
		rc = zsock_connect(s->fd, ai->ai_addr, ai->ai_addrlen);
	}
	zsock_freeaddrinfo(ai);
	if (s->fd < 0 || rc) {
		LOG_WRN("connect %s: %d", host, errno);
		return -ECONNREFUSED;
	}

	rc = mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_CLIENT,
					 MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
	if (!rc) {
		mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
		mbedtls_ssl_conf_ca_chain(&s->conf, &s->ca, NULL);
		mbedtls_ssl_conf_ciphersuites(&s->conf, ciphersuites);
		rc = mbedtls_ssl_setup(&s->ssl, &s->conf);
	}
	if (!rc) {
		rc = mbedtls_ssl_set_hostname(&s->ssl, host);
	}
	if (!rc) {
		mbedtls_ssl_set_bio(&s->ssl, &s->fd, bio_send, bio_recv, NULL);
		do {
			rc = mbedtls_ssl_handshake(&s->ssl);
		} while (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE);
	}
	if (rc) {
		LOG_WRN("TLS %s: -0x%04x (verify 0x%x)", host, (unsigned)-rc,
			mbedtls_ssl_get_verify_result(&s->ssl));
		return rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ? -EACCES : -EPROTO;
	}
	return 0;
}

static int tls_write(struct scratch *s, const char *buf, size_t len)
{
	while (len) {
		int rc = mbedtls_ssl_write(&s->ssl, (const unsigned char *)buf, len);

		if (rc == MBEDTLS_ERR_SSL_WANT_WRITE || rc == MBEDTLS_ERR_SSL_WANT_READ) {
			continue;
		}
		if (rc <= 0) {
			return -EIO;
		}
		buf += rc;
		len -= rc;
	}
	return 0;
}

/* >0 bytes read, 0 at the end of the stream, <0 errno. */
static int tls_read(struct scratch *s, uint8_t *buf, size_t len)
{
	for (;;) {
		int rc = mbedtls_ssl_read(&s->ssl, buf, len);

		if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE ||
		    rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
			continue;
		}
		if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rc == 0) {
			return 0;
		}
		if (rc < 0) {
			LOG_WRN("TLS read: -0x%04x", (unsigned)-rc);
			return rc == MBEDTLS_ERR_SSL_TIMEOUT ? -ETIMEDOUT : -EIO;
		}
		return rc;
	}
}

static const char *header_value(const char *headers, const char *name)
{
	size_t n = strlen(name);

	for (const char *p = strstr(headers, "\r\n"); p; p = strstr(p, "\r\n")) {
		p += 2;
		if (!strncasecmp(p, name, n) && p[n] == ':') {
			p += n + 1;
			while (*p == ' ') {
				p++;
			}
			return p;
		}
	}
	return NULL;
}

/*
 * GET s->url. Headers land in s->header; a 200 or 206 body goes to `body`
 * (at most `cap` bytes) from offset *got, which a nonzero value requests
 * as a Range and which tracks the bytes received. A redirect leaves its
 * target in resp->location (inside s->header).
 */
static int http_get(struct scratch *s, struct response *resp, uint8_t *body, size_t cap,
		    size_t *got, gh_ota_progress_fn progress)
{
	const char *host = s->url + strlen("https://");
	const char *path = strchr(host, '/');
	size_t have = 0, len;
	char *end = NULL;
	int rc;

	if (strncmp(s->url, "https://", 8) || !path || (size_t)(path - host) >= sizeof(s->host)) {
		return -EINVAL;
	}
	memcpy(s->host, host, path - host);
	s->host[path - host] = '\0';

	rc = tls_open(s, s->host);
	if (!rc) {
		char line[200];
		int n = snprintf(line, sizeof(line), "Host: %s\r\nUser-Agent: blikachu-pocket\r\n"
				 "Connection: close\r\n", s->host);

		if (*got) {
			n += snprintf(line + n, sizeof(line) - n, "Range: bytes=%zu-\r\n", *got);
		}
		snprintf(line + n, sizeof(line) - n, "\r\n");
		rc = tls_write(s, "GET ", 4);
		rc = rc ? rc : tls_write(s, path, strlen(path));
		rc = rc ? rc : tls_write(s, " HTTP/1.1\r\n", 11);
		rc = rc ? rc : tls_write(s, line, strlen(line));
	}
	/* Headers, then whatever body bytes arrived with them. */
	while (!rc && !end) {
		if (have == HEADER_MAX) {
			rc = -E2BIG;
			break;
		}
		rc = tls_read(s, (uint8_t *)s->header + have, HEADER_MAX - have);
		if (rc <= 0) {
			rc = rc ? rc : -ECONNRESET;
			break;
		}
		have += rc;
		s->header[have] = '\0';
		end = strstr(s->header, "\r\n\r\n");
		rc = 0;
	}
	if (rc) {
		tls_close(s);
		return rc;
	}
	*end = '\0';
	const char *clen = header_value(s->header, "content-length");

	resp->status = (int)strtol(s->header + strlen("HTTP/1.1 "), NULL, 10);
	resp->location = header_value(s->header, "location");
	len = clen ? strtoul(clen, NULL, 10) : SIZE_MAX;
	if (resp->status == 200) {
		*got = 0; /* the server sent the whole body */
	} else if (resp->status == 206 && len != SIZE_MAX) {
		len += *got;
		resp->status = 200;
	}
	resp->length = len;
	if (resp->location) {
		char *cr = strchr(resp->location, '\r');

		if (cr) {
			*cr = '\0';
		}
	}
	if (resp->status != 200 || !body) {
		tls_close(s);
		return 0;
	}
	if (resp->length == SIZE_MAX || resp->length > cap) {
		LOG_WRN("body of %zu bytes does not fit %zu", resp->length, cap);
		tls_close(s);
		return -EFBIG;
	}
	len = MIN(have - (end + 4 - s->header), resp->length - *got);
	memcpy(body + *got, end + 4, len);
	*got += len;
	while (*got < resp->length) {
		rc = tls_read(s, body + *got, resp->length - *got);
		if (rc <= 0) {
			rc = rc ? rc : -ECONNRESET;
			LOG_WRN("body stopped at %zu/%zu: %d", *got, resp->length, rc);
			break;
		}
		*got += rc;
		if (progress) {
			progress(*got, resp->length);
		}
		rc = 0;
	}
	tls_close(s);
	return rc;
}

/* Claim the staging buffer; the scratch state takes its last bytes. */
static struct scratch *begin(uint8_t **buf, size_t *cap)
{
	struct scratch *s;

	*buf = webui_staging_claim(cap);
	if (!*buf) {
		return NULL;
	}
	*cap -= ROUND_UP(sizeof(*s), 8);
	s = (struct scratch *)(*buf + *cap);
	memset(s, 0, sizeof(*s));
	s->fd = -1;
	mbedtls_x509_crt_init(&s->ca);
	if (psa_crypto_init() != PSA_SUCCESS ||
	    mbedtls_x509_crt_parse_der(&s->ca, ca_usertrust_rsa, sizeof(ca_usertrust_rsa)) ||
	    mbedtls_x509_crt_parse_der(&s->ca, ca_isrg_root_x1, sizeof(ca_isrg_root_x1))) {
		mbedtls_x509_crt_free(&s->ca);
		webui_staging_release();
		return NULL;
	}
	return s;
}

static void end(struct scratch *s)
{
	mbedtls_x509_crt_free(&s->ca);
	webui_staging_release();
}

int gh_ota_latest(char *tag, size_t cap)
{
	struct response resp = {0};
	uint8_t *buf;
	size_t room;
	struct scratch *s = begin(&buf, &room);
	int rc;

	if (!s) {
		return -EBUSY;
	}
	size_t got = 0;

	snprintf(s->url, sizeof(s->url), "https://github.com/" REPO "/releases/latest");
	rc = http_get(s, &resp, NULL, 0, &got, NULL);
	if (!rc) {
		const char *t = resp.location ? strstr(resp.location, "/releases/tag/") : NULL;

		if (resp.status / 100 == 3 && t) {
			snprintf(tag, cap, "%s", t + strlen("/releases/tag/"));
		} else if (resp.status / 100 == 3) {
			rc = -ENOENT; /* redirected to the release list: none published */
		} else {
			LOG_WRN("latest release: HTTP %d", resp.status);
			rc = resp.status == 404 ? -ENOENT : -EPROTO;
		}
	}
	end(s);
	return rc;
}

/* Download `url` (following redirects), check the image and install it. */
static int fetch_and_install(const char *url, gh_ota_progress_fn progress)
{
	struct response resp = {0};
	uint8_t *buf;
	size_t cap, len, got = 0;
	struct scratch *s = begin(&buf, &cap);
	int rc = 0;

	if (!s) {
		return -EBUSY;
	}
	snprintf(s->url, sizeof(s->url), "%s", url);
	for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
		rc = http_get(s, &resp, buf, cap, &got, progress);
		if (rc || resp.status != 301 && resp.status != 302 && resp.status != 307) {
			break;
		}
		if (!resp.location || strlen(resp.location) >= sizeof(s->url)) {
			rc = -EPROTO;
			break;
		}
		memmove(s->url, resp.location, strlen(resp.location) + 1);
	}
	/* s->url is now the asset itself: pick a dropped transfer up where it
	 * stopped. */
	for (int i = 0; i < MAX_RESUMES && got && got < resp.length &&
			(rc == -EIO || rc == -ECONNRESET || rc == -ETIMEDOUT); i++) {
		LOG_INF("resuming at %zu", got);
		rc = http_get(s, &resp, buf, cap, &got, progress);
	}
	if (!rc && resp.status != 200) {
		LOG_WRN("%s: HTTP %d", ASSET, resp.status);
		rc = resp.status == 404 ? -ENOENT : -EPROTO;
	}
	len = resp.length;
	if (!rc) {
		LOG_INF("downloaded %zu bytes, crc32 %08x", len, crc32_ieee(buf, len));
	}
	if (!rc && fw_image_check(buf, &len)) {
		rc = -EINVAL;
	}
	mbedtls_x509_crt_free(&s->ca);
	if (rc) {
		webui_staging_release();
		return rc;
	}
	LOG_INF("installing %zu bytes", len);
	fw_install(buf, len);
	return 0; /* unreachable */
}

int gh_ota_install(const char *tag, gh_ota_progress_fn progress)
{
	char url[160];

	snprintf(url, sizeof(url), "https://github.com/" REPO "/releases/download/%s/" ASSET, tag);
	return fetch_and_install(url, progress);
}

static int cmd_update_check(const struct shell *sh, size_t argc, char **argv)
{
	char tag[48];
	int rc = gh_ota_latest(tag, sizeof(tag));

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	if (rc) {
		shell_error(sh, "check failed: %d", rc);
		return rc;
	}
	shell_print(sh, "latest %s", tag);
	return 0;
}

static int cmd_update_install(const struct shell *sh, size_t argc, char **argv)
{
	int rc = gh_ota_install(argv[1], NULL);

	ARG_UNUSED(argc);
	shell_error(sh, "install failed: %d", rc);
	return rc;
}

/* Any HTTPS image URL; a file that is not a firmware image fails the check. */
static int cmd_update_url(const struct shell *sh, size_t argc, char **argv)
{
	int rc = fetch_and_install(argv[1], NULL);

	ARG_UNUSED(argc);
	shell_error(sh, "update failed: %d", rc);
	return rc;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_update,
	SHELL_CMD(check, NULL, "newest GitHub release tag", cmd_update_check),
	SHELL_CMD_ARG(install, NULL, "<tag> — install that release's firmware.bin",
		      cmd_update_install, 2, 0),
	SHELL_CMD_ARG(url, NULL, "<https-url> — download, check and install an image",
		      cmd_update_url, 2, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(update, &sub_update, "Firmware updates from GitHub releases", NULL);
