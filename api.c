#define APIVERSION "1.0"

#ifdef WIN32
# define  _WINSOCK_DEPRECATED_NO_WARNINGS
# include <winsock2.h>
#endif

#include "build_id.h"
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <inttypes.h>
#include <unistd.h>
#include <sys/time.h>
#include <time.h>
#include <math.h>
#include <stdarg.h>
#include <assert.h>
//#include <openssl/sha.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "bitcoin-config.h"
#include "sha/sha256d.h"

#include "miner.h"
#include "sysinfos.c"

#pragma comment(lib, "ws2_32.lib")

extern BOOL opt_debug;
extern BOOL opt_debug_diff;
extern BOOL opt_benchmark;
extern BOOL opt_protocol;
extern BOOL opt_extranonce;
extern BOOL opt_quiet;
extern BOOL opt_redirect;
extern int opt_timeout;
extern BOOL have_longpoll;
extern int opt_n_threads;
extern double* thr_hashrates;
extern double stratum_diff;
extern double net_diff;
extern uint32_t accepted_share_count;
extern uint32_t rejected_share_count;
extern uint32_t solved_block_count;

#ifndef WIN32
# include <errno.h>
# include <sys/socket.h>
# include <netinet/in.h>
# include <arpa/inet.h>
# include <netdb.h>
# define SOCKETTYPE long
# define SOCKETFAIL(a) ((a) < 0)
# define INVSOCK -1 /* INVALID_SOCKET */
# define INVINETADDR -1 /* INADDR_NONE */
# define CLOSESOCKET close
# define SOCKETINIT {}
# define SOCKERRMSG strerror(errno)
#else
# define SOCKETTYPE SOCKET
# define SOCKETFAIL(a) ((a) == SOCKET_ERROR)
# define INVSOCK INVALID_SOCKET
# define INVINETADDR INADDR_NONE
# define CLOSESOCKET closesocket
# define in_addr_t uint32_t
#endif




#define GROUP(g) (toupper(g))
#define PRIVGROUP GROUP('W')
#define NOPRIVGROUP GROUP('R')
#define ISPRIVGROUP(g) (GROUP(g) == PRIVGROUP)
#define GROUPOFFSET(g) (GROUP(g) - GROUP('A'))
#define VALIDGROUP(g) (GROUP(g) >= GROUP('A') && GROUP(g) <= GROUP('Z'))
#define COMMANDS(g) (apigroups[GROUPOFFSET(g)].commands)
#define DEFINEDGROUP(g) (ISPRIVGROUP(g) || COMMANDS(g) != NULL)
struct APIGROUPS {
	// This becomes a string like: "|cmd1|cmd2|cmd3|" so it's quick to search
	char *commands;
} apigroups['Z' - 'A' + 1]; // only A=0 to Z=25 (R: noprivs, W: allprivs)

struct IP4ACCESS {
	in_addr_t ip;
	in_addr_t mask;
	char group;
};

static int ips = 1;
static struct IP4ACCESS *ipaccess = NULL;

// Socket data buffers
#define MYBUFSIZ	16384
#define SOCK_REC_BUFSZ	1024

// Socket is on 127.0.0.1
#define QUEUE	10

#define ALLIP4 "0.0.0.0"

static const char *localaddr = "127.0.0.1";
static const char *UNAVAILABLE = " - API will not be available";
static time_t startup = 0;
static int bye = 0;

extern char *opt_api_allow;
extern int opt_api_listen; /* port */
extern double global_hashrate;


//extern uint32_t accepted_count;
//extern uint32_t rejected_count;
//extern uint32_t solved_count;

#define cpu_threads opt_n_threads

#define USE_MONITORING
extern float cpu_temp(int);
extern uint32_t cpu_clock(int);
//extern int cpu_fanpercent(void);

/***************************************************************/

/*****************************************************************************
 * HTTP/JSON API, xmrig-style, for GUIs and rig managers (HiveOS, Awesome
 * Miner): "GET /1/summary" returns the miner, pool and per-GPU stats as one
 * JSON object. Anything else gets 404 (the old "summary|" text and
 * WebSocket commands are gone).
 *
 * Writes: "POST /1/pause" and "POST /1/resume", optionally "?gpu=N" (a
 * worker slot as in /1/summary); "POST /1/pool"; "POST /1/quit" ends the
 * miner the way Ctrl+C does (power limits are put back), which is how the
 * desktop app stops it. They need --api-token and the header
 * "Authorization: Bearer <token>"; without --api-token there are no writes.
 * Requiring that header also stops a web page from posting here: browsers
 * preflight it, and this server answers no preflight.
 *****************************************************************************/
#include "gpu_manager.h"

extern pthread_mutex_t stats_lock;
extern struct stratum_ctx stratum;
extern int pool_index(void);
extern int pool_total(void);
extern char *opt_api_token;
extern BOOL opt_api_default;
extern char *rpc_user;

// Append s as a JSON string literal (quoted and escaped).
static char *json_str(char *p, const char *end, const char *s)
{
	if (p < end) *p++ = '"';
	for (; s && *s && p < end - 7; s++) {
		const unsigned char ch = (unsigned char)*s;
		if (ch == '"' || ch == '\\') { *p++ = '\\'; *p++ = ch; }
		else if (ch < 0x20) p += sprintf(p, "\\u%04x", ch);
		else *p++ = ch;
	}
	if (p < end) *p++ = '"';
	*p = '\0';
	return p;
}

#define JAPPEND(...) do { p += snprintf(p, end - p, __VA_ARGS__); if (p > end) p = end; } while (0)

static void json_summary(char *out, size_t outlen)
{
	char *p = out, *const end = out + outlen - 1;
	char algo[64] = { 0 };
	double hr[16] = { 0 }, total = 0.;
	const int n = opt_n_threads < 16 ? opt_n_threads : 16;
	const int ngpu = gpu_is_disabled() ? 0 : gpu_active_count();
	const time_t now = time(NULL);

	get_currentalgo(algo, sizeof(algo));
	pthread_mutex_lock(&stats_lock);
	for (int i = 0; i < n; i++) { hr[i] = thr_hashrate_live(i); total += hr[i]; }
	pthread_mutex_unlock(&stats_lock);

	JAPPEND("{\"version\":");
	p = json_str(p, end, PACKAGE_VERSION);
	JAPPEND(",\"build\":\"%s\",\"pid\":%lu", DGB_BUILD_ID, (unsigned long)GetCurrentProcessId());
	JAPPEND(",\"algo\":");
	p = json_str(p, end, algo);
	int npaused = 0;
	for (int i = 0; i < n; i++) npaused += miner_is_paused(i);
	JAPPEND(",\"uptime\":%.0f,\"hashrate\":%.2f,\"paused\":%s,", difftime(now, startup),
	        total, n && npaused == n ? "true" : "false");
	JAPPEND("\"pool\":{\"url\":");
	p = json_str(p, end, short_url ? short_url : "");
	JAPPEND(",\"connected\":%s,\"difficulty\":%.6g,\"index\":%d,\"count\":%d},",
	        stratum.conn ? "true" : "false", stratum_diff, pool_index(), pool_total());
	JAPPEND("\"shares\":{\"accepted\":%u,\"rejected\":%u,\"blocks\":%u},",
	        accepted_share_count, rejected_share_count, solved_block_count);
	JAPPEND("\"gpus\":[");
	for (int i = 0; i < ngpu && i < n; i++) {
		char name[128] = "";
		int smaj = 0, smin = 0, mem = 0;
		const int dev = gpu_device_for_thread(i);
		gpu_get_info(i, name, sizeof(name), &smaj, &smin, &mem);
		JAPPEND("%s{\"slot\":%d,\"device\":%d,\"name\":", i ? "," : "", i, dev);
		p = json_str(p, end, name);
		GpuSensors s;
		gpu_sensors_read(dev, &s);
		JAPPEND(",\"sm\":%d,\"memory_mb\":%d,\"hashrate\":%.2f,\"batch\":%u,\"failed\":%s,"
		        "\"paused\":%s,\"temp\":%d,\"power\":%d,\"fan\":%d,\"clock\":%d,\"util\":%d,"
		        "\"throttle\":[%s%s%s%s%s]",
		        smaj * 10 + smin, mem, hr[i], gpu_batch_current(i),
		        gpu_worker_is_failed(i) ? "true" : "false",
		        miner_is_paused(i) ? "true" : "false",
		        s.temp_c, s.power_w, s.fan_pct, s.sm_mhz, s.util_pct,
		        (s.throttle & GPU_THROTTLE_POWER) ? "\"power\"" : "",
		        (s.throttle & GPU_THROTTLE_POWER) && (s.throttle & ~GPU_THROTTLE_POWER) ? "," : "",
		        (s.throttle & GPU_THROTTLE_THERMAL) ? "\"thermal\"" : "",
		        (s.throttle & GPU_THROTTLE_THERMAL) && (s.throttle & GPU_THROTTLE_OTHER) ? "," : "",
		        (s.throttle & GPU_THROTTLE_OTHER) ? "\"slowdown\"" : "");
		// Efficiency, the number home miners compare cards by.
		if (s.power_w > 0)
			JAPPEND(",\"hash_per_watt\":%.2f", hr[i] / s.power_w);
		// The limit in force, and why --power-limit could not set it.
		JAPPEND(",\"power_limit\":%d", s.power_limit_w);
		const char *pl_err = gpu_power_limit_error(dev);
		if (pl_err) {
			JAPPEND(",\"power_limit_error\":");
			p = json_str(p, end, pl_err);
		}
		JAPPEND("}");
	}
	JAPPEND("]}");
}

// 1 if path (the request target) is exactly route, ignoring any query.
static int route_is(const char *path, const char *route)
{
	const size_t n = strlen(route);
	return strncmp(path, route, n) == 0 &&
	       (path[n] == ' ' || path[n] == '?' || path[n] == '\0' || path[n] == '\r');
}

// 1 if the request carries "Authorization: Bearer <opt_api_token>".
static int api_write_allowed(const char *req)
{
	if (!opt_api_token || !*opt_api_token) return 0;
	for (const char *h = strstr(req, "\r\n"); h; h = strstr(h + 2, "\r\n")) {
		if (_strnicmp(h + 2, "Authorization:", 14)) continue;
		const char *v = h + 16;
		while (*v == ' ') v++;
		if (_strnicmp(v, "Bearer ", 7)) return 0;
		v += 7;
		size_t vn = 0;
		while (v[vn] && v[vn] != '\r' && v[vn] != ' ') vn++;
		const size_t n = strlen(opt_api_token);
		if (vn != n) return 0;
		unsigned diff = 0;   // constant time over the token length
		for (size_t i = 0; i < n; i++) diff |= (unsigned char)v[i] ^ (unsigned char)opt_api_token[i];
		return diff == 0;
	}
	return 0;
}

// "?gpu=N" in the request target: N, or -1 (all) when absent.
static int query_gpu(const char *path)
{
	const char *q = strchr(path, '?'), *sp = strchr(path, ' ');
	if (!q || (sp && q > sp)) return -1;
	const char *g = strstr(q, "gpu=");
	if (!g || (sp && g > sp)) return -1;
	return atoi(g + 4);
}

// POST /1/pause, POST /1/resume.
static void api_pause(char *body, size_t len, const char *path, int pause, const char **status)
{
	const int gpu = query_gpu(path);
	if (gpu < -1 || gpu >= opt_n_threads) {
		*status = "400 Bad Request";
		snprintf(body, len, "{\"error\":\"no such gpu\"}");
		return;
	}
	const int changed = miner_set_paused(gpu, pause);
	if (changed) {
		if (gpu < 0) applog(LOG_NOTICE, "API: %s", pause ? "paused (GPUs released)" : "resumed");
		else applog(LOG_NOTICE, "API: GPU #%d %s", gpu, pause ? "paused (released)" : "resumed");
	}
	char *p = body, *const end = body + len - 1;
	JAPPEND("{\"changed\":%d,\"paused\":[", changed);
	for (int i = 0; i < opt_n_threads; i++)
		JAPPEND("%s%s", i ? "," : "", miner_is_paused(i) ? "true" : "false");
	JAPPEND("]}");
}

// GET /1/config: what the miner is running with, for a GUI to show. Never
// the pool password or the API token. Algo and GPU changes need a restart.
static void json_config(char *out, size_t outlen)
{
	char *p = out, *const end = out + outlen - 1;
	char algo[64] = { 0 };
	const int n = opt_n_threads;
	const int ngpu = gpu_is_disabled() ? 0 : gpu_active_count();

	get_currentalgo(algo, sizeof(algo));
	JAPPEND("{\"algo\":");
	p = json_str(p, end, algo);
	JAPPEND(",\"pools\":[");
	for (int i = 0; i < pool_total(); i++) {
		JAPPEND("%s", i ? "," : "");
		p = json_str(p, end, pool_url_at(i));
	}
	JAPPEND("],\"pool_index\":%d,\"user\":", pool_index());
	p = json_str(p, end, rpc_user ? rpc_user : "");
	JAPPEND(",\"threads\":%d,\"gpus\":[", n);
	for (int i = 0; i < ngpu && i < n; i++)
		JAPPEND("%s%d", i ? "," : "", gpu_device_for_thread(i));
	JAPPEND("],\"intensity\":");
	if (gpu_intensity_is_auto())
		JAPPEND("\"auto\"");
	else {
		JAPPEND("[");
		for (int i = 0; i < ngpu && i < n; i++)
			JAPPEND("%s%d", i ? "," : "", gpu_intensity_for(i));
		JAPPEND("]");
	}
	JAPPEND(",\"api\":{\"port\":%d,\"writes\":%s}}", opt_api_listen,
	        opt_api_token && *opt_api_token ? "true" : "false");
}

// POST /1/pool with a JSON body: {"index":N} switches to a configured pool,
// {"url":"host:port","user":"WALLET.worker","pass":"x"} sets one (user and
// pass optional). Either way it becomes the primary pool.
static void api_pool(char *body, size_t len, const char *req, const char **status)
{
	const char *b = strstr(req, "\r\n\r\n");
	json_error_t jerr;
	json_t *j = b ? json_loads(b + 4, 0, &jerr) : NULL;
	const char *err = NULL;

	if (!j || !json_is_object(j))
		err = "body must be a JSON object";
	else {
		json_t *ji = json_object_get(j, "index"), *ju = json_object_get(j, "url"),
		       *jn = json_object_get(j, "user"), *jp = json_object_get(j, "pass");
		if ((ji && !json_is_integer(ji)) || (ju && !json_is_string(ju)) ||
		    (jn && !json_is_string(jn)) || (jp && !json_is_string(jp)))
			err = "index is a number; url, user and pass are strings";
		else if (ji && (json_integer_value(ji) < 0 || json_integer_value(ji) >= pool_total()))
			err = "no such pool index";
		else
			err = pool_request(ji ? (int)json_integer_value(ji) : -1,
			                   ju ? json_string_value(ju) : NULL,
			                   jn ? json_string_value(jn) : NULL,
			                   jp ? json_string_value(jp) : NULL);
	}
	if (j) json_decref(j);
	if (err) {
		*status = "400 Bad Request";
		char *p = body, *const end = body + len - 1;
		JAPPEND("{\"error\":");
		p = json_str(p, end, err);
		JAPPEND("}");
		return;
	}
	*status = "202 Accepted";   // the stratum thread reconnects within a second
	snprintf(body, len, "{\"queued\":true}");
}

// send() all of buf (it may take several calls for a big one).
static void send_all(SOCKETTYPE c, const char *buf, int len)
{
	while (len > 0) {
		const int n = send(c, buf, len, 0);
		if (n <= 0) return;
		buf += n; len -= n;
	}
}

// GET /: the dashboard (web/dashboard.html, embedded at build time). It only
// talks to this API, so the CSP shuts everything else out, and it can't be
// framed (no clickjacking of its pause/pool buttons).
extern const char api_dashboard_html[];
static void http_dashboard(SOCKETTYPE c)
{
	char head[512];
	const int blen = (int)strlen(api_dashboard_html);
	const int hlen = snprintf(head, sizeof(head),
		"HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
		"Content-Length: %d\r\nCache-Control: no-store\r\nConnection: close\r\n"
		"Content-Security-Policy: default-src 'none'; script-src 'unsafe-inline'; "
		"style-src 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'\r\n"
		"X-Frame-Options: DENY\r\nX-Content-Type-Options: nosniff\r\n\r\n", blen);
	send_all(c, head, hlen);
	send_all(c, api_dashboard_html, blen);
}

// Answer an HTTP request ("GET /1/..." or "POST /1/..."). Returns 1 if handled.
static int http_api(SOCKETTYPE c, const char *req)
{
	static char body[MYBUFSIZ];
	const char *status = "200 OK";
	char head[256];
	const int post = strncmp(req, "POST ", 5) == 0;
	const char *path = req + (post ? 5 : 4);

	const int pause = route_is(path, "/1/pause"), resume = route_is(path, "/1/resume");
	const int pool = route_is(path, "/1/pool");
	const int quit = route_is(path, "/1/quit");
	int quit_now = 0;

	if (!post && route_is(path, "/1/summary"))
		json_summary(body, sizeof(body));
	else if (!post && route_is(path, "/1/config"))
		json_config(body, sizeof(body));
	else if (post && (pause || resume || pool || quit)) {
		if (!api_write_allowed(req)) {
			status = "403 Forbidden";
			snprintf(body, sizeof(body), "{\"error\":\"%s\"}", opt_api_token
			         ? "wrong or missing Authorization: Bearer token"
			         : "API writes are off; start the miner with --api-token");
		} else if (quit) {
			snprintf(body, sizeof(body), "{\"quit\":true}");
			quit_now = 1;
		} else if (pool)
			api_pool(body, sizeof(body), req, &status);
		else
			api_pause(body, sizeof(body), path, pause, &status);
	}
	else {
		status = "404 Not Found";
		snprintf(body, sizeof(body), "{\"error\":\"not found\"}");
	}
	const int blen = (int)strlen(body);
	const int hlen = snprintf(head, sizeof(head),
		"HTTP/1.1 %s\r\nContent-Type: application/json\r\n"
		"Content-Length: %d\r\nCache-Control: no-store\r\nConnection: close\r\n"
		"X-Content-Type-Options: nosniff\r\n\r\n",
		status, blen);
	send_all(c, head, hlen);
	send_all(c, body, blen);
	if (quit_now) {
		applog(LOG_NOTICE, "Quit requested through the API");
		CLOSESOCKET(c);
		proper_exit(0);
	}
	return 1;
}

/*
 * N.B. IP4 addresses are by Definition 32bit big endian on all platforms
 */
static void setup_ipaccess()
{
	char *buf = NULL, *ptr, *comma, *slash, *dot;
	int ipcount, mask, octet, i;
	char group;

	buf = (char*) calloc(1, strlen(opt_api_allow) + 1);
	if (unlikely(!buf))
		proper_exit(1);//, "Failed to malloc ipaccess buf");

	strcpy(buf, opt_api_allow);
	ipcount = 1;
	ptr = buf;
	while (*ptr) if (*(ptr++) == ',')
		ipcount++;

	// possibly more than needed, but never less
	ipaccess = (struct IP4ACCESS *) calloc(ipcount, sizeof(struct IP4ACCESS));
	if (unlikely(!ipaccess))
		proper_exit(1);//, "Failed to calloc ipaccess");

	ips = 0;
	ptr = buf;
	while (ptr && *ptr) {
		while (*ptr == ' ' || *ptr == '\t')
			ptr++;

		if (*ptr == ',') {
			ptr++;
			continue;
		}

		comma = strchr(ptr, ',');
		if (comma)
			*(comma++) = '\0';

		group = NOPRIVGROUP;

		if (isalpha(*ptr) && *(ptr+1) == ':') {
			if (DEFINEDGROUP(*ptr))
				group = GROUP(*ptr);
			ptr += 2;
		}

		ipaccess[ips].group = group;

		if (strcmp(ptr, ALLIP4) == 0)
			ipaccess[ips].ip = ipaccess[ips].mask = 0;
		else
		{
			slash = strchr(ptr, '/');
			if (!slash)
				ipaccess[ips].mask = 0xffffffff;
			else {
				*(slash++) = '\0';
				mask = atoi(slash);
				if (mask < 1 || mask > 32)
					goto popipo; // skip invalid/zero

				ipaccess[ips].mask = 0;
				while (mask-- >= 0) {
					octet = 1 << (mask % 8);
					ipaccess[ips].mask |= (octet << (24 - (8 * (mask >> 3))));
				}
			}

			ipaccess[ips].ip = 0; // missing default to '.0'
			for (i = 0; ptr && (i < 4); i++) {
				dot = strchr(ptr, '.');
				if (dot)
					*(dot++) = '\0';
				octet = atoi(ptr);

				if (octet < 0 || octet > 0xff)
					goto popipo; // skip invalid

				ipaccess[ips].ip |= (octet << (24 - (i * 8)));

				ptr = dot;
			}

			ipaccess[ips].ip &= ipaccess[ips].mask;
		}

		ips++;
popipo:
		ptr = comma;
	}

	free(buf);
}

static BOOL check_connect(struct sockaddr_in *cli, char **connectaddr, char *group)
{
	BOOL addrok = FALSE;

	*connectaddr = inet_ntoa(cli->sin_addr);

	*group = NOPRIVGROUP;
	if (opt_api_allow) {
		int client_ip = htonl(cli->sin_addr.s_addr);
		for (int i = 0; i < ips; i++) {
			if ((client_ip & ipaccess[i].mask) == ipaccess[i].ip) {
				addrok =TRUE;
				*group = ipaccess[i].group;
				break;
			}
		}
	}
	else
		addrok = (strcmp(*connectaddr, localaddr) == 0);

	return addrok;
}

// DNS rebinding: a web page on a name that resolves to 127.0.0.1 would be
// same-origin with this API. Browsers always send the Host they used, so
// accept only an IP address or "localhost" there (no Host: not a browser).
static int host_ok(const char *req, const char *hend)
{
	for (const char *h = strstr(req, "\r\n"); h && h < hend; h = strstr(h + 2, "\r\n")) {
		if (_strnicmp(h + 2, "Host:", 5)) continue;
		const char *v = h + 7;
		while (*v == ' ' || *v == '\t') v++;
		size_t n = strcspn(v, "\r\n");
		if (n == 0) return 0;
		if (*v == '[') return 1;                       // [::1]:port
		size_t name = strcspn(v, ":\r\n");             // drop :port
		if (name == 9 && !_strnicmp(v, "localhost", 9)) return 1;
		for (size_t i = 0; i < name; i++)
			if (!(isdigit((unsigned char)v[i]) || v[i] == '.')) return 0;
		return name > 0;
	}
	return 1;
}

// Read the rest of an HTTP request into buf (n bytes so far, cap total):
// clients may send the headers and the body in separate packets. Gives up
// after 2 s of silence. Returns the new length.
static int http_read_rest(SOCKETTYPE c, char *buf, int n, int cap)
{
	for (;;) {
		buf[n] = '\0';
		const char *hend = strstr(buf, "\r\n\r\n");
		if (hend) {
			long want = 0;
			for (const char *h = strstr(buf, "\r\n"); h && h < hend; h = strstr(h + 2, "\r\n"))
				if (!_strnicmp(h + 2, "Content-Length:", 15)) { want = atol(h + 17); break; }
			if (want <= 0 || (hend + 4 - buf) + want <= n) return n;
		}
		if (n >= cap) return n;
		fd_set rd;
		struct timeval tv = { 2, 0 };
		FD_ZERO(&rd);
		FD_SET(c, &rd);
		if (select((int)c + 1, &rd, NULL, NULL, &tv) <= 0) return n;
		const int got = recv(c, buf + n, cap - n, 0);
		if (got <= 0) return n;
		n += got;
	}
}

static void api()
{
	const char *addr = opt_api_allow;
	unsigned short port = (unsigned short) opt_api_listen; // 4048
	char buf[MYBUFSIZ];
	int c, n, bound;
	char *connectaddr;
	char *binderror = NULL;
	char group;
	time_t bindstart;
	struct sockaddr_in serv;
	struct sockaddr_in cli;
	uint32_t/*socklen_t*/ clisiz;
	BOOL addrok = FALSE;
	long long counter;

	SOCKETTYPE *apisock;
	if (!opt_api_listen && opt_debug) {
		applog(LOG_DEBUG, "API disabled");
		return;
	}

	if (opt_api_allow) {
		setup_ipaccess();
		if (ips == 0) {
			applog(LOG_WARNING, "API not running (no valid IPs specified)%s", UNAVAILABLE);
		}
	}

	apisock = (SOCKETTYPE*) calloc(1, sizeof(*apisock));
	*apisock = INVSOCK;

	sleep(1);

	*apisock = socket(AF_INET, SOCK_STREAM, 0);
	if (*apisock == INVSOCK) {
		applog(LOG_ERR, "API initialisation failed (%s)%s", strerror(errno), UNAVAILABLE);
		return;
	}

	memset(&serv, 0, sizeof(serv));
	serv.sin_family = AF_INET;
	serv.sin_addr.s_addr = inet_addr(addr);
	if (serv.sin_addr.s_addr == (in_addr_t)INVINETADDR) {
		applog(LOG_ERR, "API initialisation 2 failed (%s)%s", strerror(errno), UNAVAILABLE);
		return;
	}

	serv.sin_port = htons(port);
	if ((ntohl(serv.sin_addr.s_addr) >> 24) != 127)
		applog(LOG_WARNING, "API listens on %s: other computers on the network can read the "
		       "miner's status (wallet, pool) and, with the token, control it; the token "
		       "is sent unencrypted", addr);

#ifndef WIN32
	// On linux with SO_REUSEADDR, bind will get the port if the previous
	// socket is closed (even if it is still in TIME_WAIT) but fail if
	// another program has it open - which is what we want
	int optval = 1;
	// If it doesn't work, we don't really care - just show a debug message
	if (SOCKETFAIL(setsockopt(*apisock, SOL_SOCKET, SO_REUSEADDR, (void *)(&optval), sizeof(optval))))
	        applog(LOG_DEBUG, "API setsockopt SO_REUSEADDR failed (ignored): %s", SOCKERRMSG);
#else
	// On windows a 2nd program can bind to a port>1024 already in use unless
	// SO_EXCLUSIVEADDRUSE is used - however then the bind to a closed port
	// in TIME_WAIT will fail until the timeout - so we leave the options alone
#endif

#ifdef WIN32
	// The default status API (no -b): take the port exclusively, so a second
	// miner cannot listen on it too, and try only once.
	if (opt_api_default) {
		BOOL excl = TRUE;
		setsockopt(*apisock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof(excl));
	}
#endif
	if (opt_api_default) {
		if (bind(*apisock, (struct sockaddr *)(&serv), sizeof(serv)) < 0) {
			applog(LOG_INFO, "Status API off: port %d is in use (another miner?)", port);
			CLOSESOCKET(*apisock);
			free(apisock);
			return;
		}
		applog(LOG_INFO, "Status API (read-only): http://127.0.0.1:%d/1/summary", port);
	}

	// try for 1 minute ... in case the old one hasn't completely gone yet
	bound = opt_api_default;
	bindstart = time(NULL);
	while (bound == 0) {
		if (bind(*apisock, (struct sockaddr *)(&serv), sizeof(serv)) < 0) {
			binderror = strerror(errno);
			if ((time(NULL) - bindstart) > 61)
				break;
			else {
				if (!opt_quiet || opt_debug)
					applog(LOG_WARNING, "API bind to port %d failed - trying again in 20sec", port);
				sleep(20);
			}
		}
		else
			bound = 1;
	}

	if (bound == 0) {
		applog(LOG_WARNING, "API bind to port %d failed (%s)%s", port, binderror, UNAVAILABLE);
		free(apisock);
		return;
	}

	if (SOCKETFAIL(listen(*apisock, QUEUE))) {
		applog(LOG_ERR, "API initialisation 3 failed (%s)%s", strerror(errno), UNAVAILABLE);
		CLOSESOCKET(*apisock);
		free(apisock);
		return;
	}

	counter = 0;
	while (bye == 0) {
		counter++;

		clisiz = sizeof(cli);
		if (SOCKETFAIL(c = accept((SOCKETTYPE)*apisock, (struct sockaddr *)(&cli), &clisiz))) {
			applog(LOG_ERR, "API failed (%s)%s", strerror(errno), UNAVAILABLE);
			CLOSESOCKET(*apisock);
			free(apisock);
			return;
		}

		addrok = check_connect(&cli, &connectaddr, &group);
		if (opt_debug && opt_protocol)
			applog(LOG_DEBUG, "API: connection from %s - %s",
				connectaddr, addrok ? "Accepted" : "Ignored");

		if (addrok) {
			// a client that connects and sends nothing must not hold up the API
			DWORD rto = 3000;
			setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rto, sizeof(rto));
			n = recv(c, &buf[0], SOCK_REC_BUFSZ, 0);
			if (SOCKETFAIL(n) || n <= 0) {
				CLOSESOCKET(c);
				continue;
			}
			buf[n] = '\0';
			const int dash = strncmp(buf, "GET / ", 6) == 0 || strncmp(buf, "GET /?", 6) == 0 ||
			                 strncmp(buf, "GET /index.html", 15) == 0;
			const int json = strncmp(buf, "GET /1/", 7) == 0 || strncmp(buf, "POST /1/", 8) == 0;
			if (dash || json)
				n = http_read_rest(c, buf, n, 8192);   // headers (and body) in full
			const char *hend = strstr(buf, "\r\n\r\n");
			if ((dash || json) && !host_ok(buf, hend ? hend : buf + n)) {
				static const char bad[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
				send_all(c, bad, (int)sizeof(bad) - 1);
			} else if (dash)
				http_dashboard(c);
			else if (json)
				http_api(c, buf);
			else {
				static const char nf[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
				send_all(c, nf, (int)sizeof(nf) - 1);
			}
			CLOSESOCKET(c);
		}
		else
			CLOSESOCKET(c);
	}

	CLOSESOCKET(*apisock);
	free(apisock);
}

/* external access */
void *api_thread(void *userdata)
{
	struct thr_info *mythr = (struct thr_info*)userdata;

	startup = time(NULL);
	api();
	tq_freeze(mythr->q);

	if (bye) {
		// quit command
		proper_exit(1);
	}

	return NULL;
}
