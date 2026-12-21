#ifndef __MINER_H__
#define __MINER_H__


#define USER_AGENT PACKAGE_NAME "/" PACKAGE_VERSION
#define MAX_CPUS 16

#ifdef _MSC_VER

#undef USE_ASM  /* to fix */

#ifdef NOASM
#undef USE_ASM
#endif

/* missing arch defines for msvc */
#if defined(_M_X64)
#define __i386__ 1
#define __x86_64__ 1
#elif defined(_M_X86)
#define __i386__ 1
#endif

#endif /* _MSC_VER */

// prevent questions from ARM users that don't read the requirements.
#if !defined(__x86_64__)
//#error "CPU architecture not supported. Consult the requirements for supported CPUs."
#endif

#include <stdbool.h>
#include <inttypes.h>
#include <sys/time.h>

#include <pthread.h>
#include <jansson.h>

#ifdef STDC_HEADERS
# include <stdlib.h>
# include <stddef.h>
#else
# ifdef HAVE_STDLIB_H
#  include <stdlib.h>
# endif
#endif

/*
#ifndef min
#define min(a,b) (a>b ? (b) :(a))
#endif
#ifndef max 
#define max(a,b) (a<b ? (b) : (a))
#endif
*/

//#ifdef HAVE_ALLOCA_H
//# include <alloca.h>
//#elif !defined alloca
# ifdef __GNUC__
//#  define alloca __builtin_alloca
# elif defined _AIX
#  define alloca __alloca
# elif defined _MSC_VER
#  include <malloc.h>
#  define alloca _alloca
# elif !defined HAVE_ALLOCA
#  ifdef  __cplusplus
extern "C"
#  endif
void *alloca (size_t);
# endif
//#endif

#ifdef HAVE_SYSLOG_H
#include <syslog.h>
#define LOG_BLUE  0x10 /* unique value */
#define LOG_MAJR  0x11 /* unique value */
#define LOG_MINR  0x12 /* unique value */
#define LOG_GREEN 0x13 /* unique value */
#define LOG_PINK  0x14 /* unique value */
#else
enum {
   LOG_CRIT,
   LOG_ERR,
	LOG_WARNING,
	LOG_NOTICE,
	LOG_INFO,
	LOG_DEBUG,
   /* custom notices */
	LOG_BLUE  = 0x10,
   LOG_MAJR  = 0x11,
   LOG_MINR  = 0x12,
   LOG_GREEN = 0x13,
   LOG_PINK  = 0x14 };
#endif

#define WORK_ALIGNMENT 64

// When working with dynamically allocated memory to guarantee data alignment
// for large vectors. Physical block size must be extended by alignment number
// of bytes when allocated. free() should use the physical pointer returned by
// malloc(), not the aligned pointer. All others shoujld use the logical,
// aligned, pointer returned by this function. 
static inline void *align_ptr( const void *ptr, const uint64_t alignment )
{
  const uint64_t mask = alignment - 1;
  return (void*)( ( ((const uint64_t)ptr) + mask ) & (~mask) );
}

extern BOOL is_power_of_2( int n );

static inline BOOL is_windows(void)
{
#ifdef WIN32
	return TRUE;
#else
	return FALSE;
#endif
}
 
#include "compat.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

//#if ((__GNUC__ > 4) || (__GNUC__ == 4 && __GNUC_MINOR__ >= 3))
//#define WANT_BUILTIN_BSWAP
//#else
#ifndef bswap_32
#define bswap_32(x) ((((x) << 24) & 0xff000000u) | (((x) << 8) & 0x00ff0000u) \
                   | (((x) >> 8) & 0x0000ff00u) | (((x) >> 24) & 0x000000ffu))
#endif
//#endif

static inline uint32_t swab32(uint32_t v)
{
#ifdef WANT_BUILTIN_BSWAP
   return __builtin_bswap32(v);
#else
	return bswap_32(v);
#endif
}

// Swap any two variables of the same type without using a temp
#define swap_vars(a,b) a^=b; b^=a; a^=b;

#ifdef HAVE_SYS_ENDIAN_H
#include <sys/endian.h>
#endif

typedef unsigned char uchar;

#if !HAVE_DECL_BE32DEC
static inline uint32_t be32dec(const void *pp)
{
	const uint8_t *p = (uint8_t const *)pp;
	return ((uint32_t)(p[3]) + ((uint32_t)(p[2]) << 8) +
	    ((uint32_t)(p[1]) << 16) + ((uint32_t)(p[0]) << 24));
}
#endif

#if !HAVE_DECL_LE32DEC
static inline uint32_t le32dec(const void *pp)
{
	const uint8_t *p = (uint8_t const *)pp;
	return ((uint32_t)(p[0]) + ((uint32_t)(p[1]) << 8) +
	    ((uint32_t)(p[2]) << 16) + ((uint32_t)(p[3]) << 24));
}
#endif

#if !HAVE_DECL_BE32ENC
static inline void be32enc(void *pp, uint32_t x)
{
	uint8_t *p = (uint8_t *)pp;
	p[3] = x & 0xff;
	p[2] = (x >> 8) & 0xff;
	p[1] = (x >> 16) & 0xff;
	p[0] = (x >> 24) & 0xff;
}
#endif

// Deprecated in favour of mm64_bswap_32
//
// This is a poorman's SIMD instruction, use 64 bit instruction to encode 2
// uint32_t. This function flips endian on two adjacent 32 bit quantities
// aligned to 64 bits. If source is LE output is BE, and vice versa.
static inline void swab32_x2( uint64_t* dst, uint64_t src )
{
   *dst =   ( ( src & 0xff000000ff000000 ) >> 24 )
          | ( ( src & 0x00ff000000ff0000 ) >>  8 )
          | ( ( src & 0x0000ff000000ff00 ) <<  8 )
          | ( ( src & 0x000000ff000000ff ) << 24 );
}

static inline void swab32_array( uint32_t* dst_p, uint32_t* src_p, int n )
{
   // Assumes source is LE
   for ( int i=0; i < n/2; i++ )
      swab32_x2( &((uint64_t*)dst_p)[i], ((uint64_t*)src_p)[i] );
//   if ( n % 2 )
//      be32enc( &dst_p[ n-1 ], src_p[ n-1 ] );
}

#if !HAVE_DECL_LE32ENC
static inline void le32enc(void *pp, uint32_t x)
{
	uint8_t *p = (uint8_t *)pp;
	p[0] = x & 0xff;
	p[1] = (x >> 8) & 0xff;
	p[2] = (x >> 16) & 0xff;
	p[3] = (x >> 24) & 0xff;
}
#endif

#if !HAVE_DECL_LE16DEC
static inline uint16_t le16dec(const void *pp)
{
	const uint8_t *p = (uint8_t const *)pp;
	return ((uint16_t)(p[0]) + ((uint16_t)(p[1]) << 8));
}
#endif

#if !HAVE_DECL_LE16ENC
static inline void le16enc(void *pp, uint16_t x)
{
	uint8_t *p = (uint8_t *)pp;
	p[0] = x & 0xff;
	p[1] = (x >> 8) & 0xff;
}
#endif

#if JANSSON_MAJOR_VERSION >= 2
#define JSON_LOADS(str, err_ptr) json_loads(str, 0, err_ptr)
#define JSON_LOADF(path, err_ptr) json_load_file(path, 0, err_ptr)
#else
#define JSON_LOADS(str, err_ptr) json_loads(str, err_ptr)
#define JSON_LOADF(path, err_ptr) json_load_file(path, err_ptr)
#endif


void sha256_init(uint32_t *state);
void sha256_transform(uint32_t *state, const uint32_t *block, int swap);
//void sha256d(unsigned char *hash, const unsigned char *data, int len);

#ifdef USE_ASM
#if defined(__ARM_NEON__) || defined(__i386__) || defined(__x86_64__)
#define HAVE_SHA256_4WAY 1
int sha256_use_4way();
void sha256_init_4way(uint32_t *state);
void sha256_transform_4way(uint32_t *state, const uint32_t *block, int swap);
#endif
//#if defined(__x86_64__) && defined(USE_AVX2)
#if defined(__x86_64__) && defined(__AVX2__)
#define HAVE_SHA256_8WAY 1
int sha256_use_8way();
void sha256_init_8way(uint32_t *state);
void sha256_transform_8way(uint32_t *state, const uint32_t *block, int swap);
#endif
#endif

struct work;

void work_free(struct work *w);
void work_copy(struct work *dest, const struct work *src);



/* api related */
void *api_thread(void *userdata);

struct cpu_info {
	int thr_id;
	int accepted;
	int rejected;
	double khashes;
	BOOL has_monitoring;
	float cpu_temp;
	int cpu_fan;
	uint32_t cpu_clock;
};

struct thr_api {
	int id;
	pthread_t pth;
	struct thread_q	*q;
};
/* end of api */
extern BOOL opt_debug;
extern BOOL opt_debug_diff;
extern BOOL opt_benchmark;
extern BOOL opt_protocol;
extern BOOL opt_extranonce;
extern BOOL opt_quiet;
extern BOOL opt_redirect;
extern int opt_timeout;
extern int opt_gpu_intensity;
int  gpu_intensity_for( int thr_id );
int  gpu_intensity_is_auto( void );
int      gpu_batch_is_auto( void );
uint32_t gpu_batch_next( int thr_id, uint32_t fixed, uint32_t hi );
void     gpu_batch_record( int thr_id, uint32_t nonces, double ms, uint32_t hi );
double   gpu_now_ms( void );
int      gpu_worker_is_failed( int thr_id );
// Pause/resume (API). thr_id -1 = every worker. Returns how many changed.
int      miner_set_paused( int thr_id, int paused );
int      miner_is_paused( int thr_id );
// Pool changes from the API (applied by the stratum thread). NULL or an error.
const char *pool_request( int index, const char *url, const char *user, const char *pass );
const char *pool_url_at( int i );
uint32_t gpu_batch_current( int thr_id );
void gpu_worker_failed( int thr_id, const char *what );
void gpu_worker_ok( int thr_id );
extern int opt_testnet;
extern BOOL have_longpoll;
extern int opt_n_threads;
extern int opt_priority;

extern enum algos opt_algo;
extern char* rpc_userpass;
extern const char* gbt_lp_req;
extern const char* getwork_req;
extern BOOL have_stratum;
extern BOOL use_syslog;
extern BOOL use_colors;
extern pthread_mutex_t applog_lock;
extern struct thr_info* thr_info;
extern int stratum_thr_id;
extern int api_thr_id;
extern struct work_restart* work_restart;
extern uint32_t opt_work_size;
extern double* thr_hashrates;
double thr_hashrate_live(int i);
extern double global_hashrate;
extern double stratum_diff;
extern double net_diff;
extern double net_hashrate;
extern int opt_param_n;
extern double opt_diff_factor;
extern double opt_target_factor;
extern BOOL allow_mininginfo;
extern pthread_rwlock_t g_work_lock;
extern time_t g_work_time;
extern BOOL opt_stratum_stats;
extern int num_cpus;
extern int num_cpugroups;
extern BOOL opt_hash_meter;
extern pthread_mutex_t applog_lock;
extern pthread_mutex_t stats_lock;
extern BOOL opt_sapling;
extern const int pk_buffer_size_max;
extern int pk_buffer_size;


#define JSON_RPC_LONGPOLL	(1 << 0)
#define JSON_RPC_QUIET_404	(1 << 1)
#define JSON_RPC_IGNOREERR  (1 << 2)

#define JSON_BUF_LEN 512

#define CL_N    "\x1B[0m"
#define CL_RED  "\x1B[31m"
#define CL_GRN  "\x1B[32m"
#define CL_YLW  "\x1B[33m"  // dark yellow
#define CL_BLU  "\x1B[34m"
#define CL_MAG  "\x1B[35m"  // purple
#define CL_CYN  "\x1B[36m"

#define CL_BLK  "\x1B[22;30m" /* black */
#define CL_RD2  "\x1B[22;31m" /* red */
#define CL_GR2  "\x1B[22;32m" /* green */
#define CL_BRW  "\x1B[22;33m" /* brown */
#define CL_BL2  "\x1B[22;34m" /* blue */
#define CL_MA2  "\x1B[22;35m" /* purple */
#define CL_CY2  "\x1B[22;36m" /* cyan */
#define CL_SIL  "\x1B[22;37m" /* gray */

#ifdef WIN32
#define CL_GRY  "\x1B[01;30m" /* dark gray */
#else
#define CL_GRY  "\x1B[90m"    /* dark gray selectable in putty */
#endif
#define CL_LRD  "\x1B[01;31m" /* bright red */
#define CL_LGR  "\x1B[01;32m" /* bright green */
#define CL_YL2  "\x1B[01;33m" /* bright yellow */
#define CL_LBL  "\x1B[01;34m" /* light blue */
#define CL_LMA  "\x1B[01;35m" /* light magenta */
#define CL_LCY  "\x1B[01;36m" /* light cyan */

#define CL_WHT  "\x1B[01;37m" /* white */

void   applog(int prio, const char *fmt, ...);
void   applog2(int prio, const char *fmt, ...);

// Installed hook that applog()/applog2() use to emit fully-formatted
// log lines instead of printf/vfprintf to stdout. Non-NULL means an
// alternate log sink is active (e.g. the Win32 Console TUI's scrolling
// log region). When NULL, log lines go to stdout normally.
extern void (* volatile log_writer)(const char *line);

// Parallel flag + extern function path: log_writer_hooked becomes 1
// when the TUI is installed and stays 1 until teardown. tui_log_write
// is defined in dgbminergpu.c. This sidesteps a bug where the function-
// pointer value of log_writer is getting zeroed by something between
// applog2 calls.
extern volatile int tui_log_hooked;
void tui_log_write(const char *line);  /* provided by dgbminergpu.c */

void   restart_threads(void);
extern void cbin2hex(char *out, const char *in, size_t len);
void   bin2hex( char *s, const unsigned char *p, size_t len );
char  *abin2hex( const unsigned char *p, size_t len );
char  *bebin2hex( const unsigned char *p, size_t len );
BOOL   hex2bin( unsigned char *p, const char *hexstr, const size_t len );
BOOL   jobj_binary( const json_t *obj, const char *key, void *buf,
                    size_t buflen );
int    varint_encode( unsigned char *p, uint64_t n );
size_t address_to_script( unsigned char *out, size_t outsz, const char *addr );
int    timeval_subtract( struct timeval *result, struct timeval *x,
                           struct timeval *y);

// Segwit BEGIN
extern void memrev(unsigned char *p, size_t len);
// Segwit END

// Bitcoin formula for converting difficulty to an equivalent
// number of hashes.
//
//     https://en.bitcoin.it/wiki/Difficulty
//     hash = diff * 2**32

#define EXP16 65536.
#define EXP32 4294967296.
extern const long double exp32;  // 2**32
extern const long double exp48;  // 2**48
extern const long double exp64;  // 2**64
extern const long double exp96;  // 2**96
extern const long double exp128; // 2**128
extern const long double exp160; // 2**160

BOOL   fulltest( const uint32_t *hash, const uint32_t *target );
BOOL   valid_hash( const void*, const void* );

extern double hash_to_diff( const void* );
extern void diff_to_hash( uint32_t*, const double );
extern double nbits_to_diff( uint32_t );

double hash_target_ratio( uint32_t* hash, uint32_t* target );
void   work_set_target_ratio( struct work* work, const void *hash );

struct thr_info {
        int id;
        pthread_t pth;
        pthread_attr_t attr;
        struct thread_q *q;
        struct cpu_info cpu;
};

//int test_hash_and_submit( struct work *work, const void *hash,
//                           struct thr_info *thr );

BOOL submit_solution( struct work *work, const void *hash,
                      struct thr_info *thr );

void   get_currentalgo( char* buf, int sz );
/*
BOOL   has_sha();
BOOL   has_aes_ni();
BOOL   has_avx1();
BOOL   has_avx2();
BOOL   has_avx512f();
BOOL   has_sse2();
BOOL   has_xop();
BOOL   has_fma3();
BOOL   has_sse42();
BOOL   has_sse();
void   cpu_bestfeature( char *outbuf, size_t maxsz );
void   cpu_getname(char *outbuf, size_t maxsz);
void   cpu_getmodelid(char *outbuf, size_t maxsz);
void   cpu_brand_string( char* s );

float cpu_temp( int core );
*/

__declspec(align(64)) struct work
{
    __declspec(align(64)) uint32_t target[8]/* __attribute__ ((aligned (64)))*/;
    __declspec(align(64)) uint32_t data[48] /*__attribute__ ((aligned (64)))*/;
	double targetdiff;
	double sharediff;
   double stratum_diff;
	int height;
	char *txs;
   int tx_count;
   char *workid;
	char *job_id;
	size_t xnonce2_len;
	unsigned char *xnonce2;
   BOOL sapling;
   BOOL stale;
} /*__attribute__ ((aligned (WORK_ALIGNMENT)))*/;

__declspec(align(64)) struct stratum_job
{
	unsigned char prevhash[32];
   unsigned char final_sapling_hash[32];
   char *job_id;
	size_t coinbase_size;
	unsigned char *coinbase;
	unsigned char *xnonce2;
	int merkle_count;
   int merkle_buf_size;
   unsigned char **merkle;
	unsigned char version[4];
	unsigned char nbits[4];
	unsigned char ntime[4];
	double diff;
   BOOL clean;
   // for x16rt-veil
   unsigned char extra[64];
   unsigned char denom10[32];
   unsigned char denom100[32];
   unsigned char denom1000[32];
   unsigned char denom10000[32];
   unsigned char proofoffullnode[32];

} /*__attribute__ ((aligned (64)))*/;

__declspec(align(64)) struct stratum_ctx {
	char *url;

	struct net_conn *conn;   // NULL when disconnected (net.c)
	size_t sockbuf_size;
	char *sockbuf;
	pthread_mutex_t sock_lock;

	double next_diff;
	double sharediff;

	char *session_id;
	size_t xnonce1_size;
	unsigned char *xnonce1;
	size_t xnonce2_size;
	struct stratum_job job;
    __declspec(align(64)) struct work work /*__attribute__ ((aligned (64)))*/;
	pthread_mutex_t work_lock;

   int block_height;
   BOOL new_job;  
} /*__attribute__ ((aligned (64)))*/;

BOOL stratum_socket_full(struct stratum_ctx *sctx, int timeout);
BOOL stratum_send_line(struct stratum_ctx *sctx, char *s);
BOOL  stratum_probe(const char *url);
char *stratum_recv_line(struct stratum_ctx *sctx);
BOOL stratum_connect(struct stratum_ctx *sctx, const char *url);
void stratum_disconnect(struct stratum_ctx *sctx);
BOOL stratum_subscribe(struct stratum_ctx *sctx);
BOOL stratum_authorize(struct stratum_ctx *sctx, const char *user, const char *pass);
BOOL stratum_handle_method(struct stratum_ctx *sctx, const char *s);
BOOL stratum_suggest_difficulty( struct stratum_ctx *sctx, double diff );


extern BOOL aes_ni_supported;
extern char *rpc_user;
extern char *short_url;

struct thread_q;

struct thread_q *tq_new(void);
void tq_free(struct thread_q *tq);
BOOL tq_push(struct thread_q *tq, void *data);
void *tq_pop(struct thread_q *tq, const struct timespec *abstime);
void tq_freeze(struct thread_q *tq);
void tq_thaw(struct thread_q *tq);

void parse_arg(int key, char *arg);
void parse_config(json_t *config, char *ref);
void proper_exit(int reason);

void applog_hash(void *hash);
void format_hashrate(double hashrate, char *output);
void print_hash_tests(void);

void scale_hash_for_display ( double* hashrate, char* units );
void format_number_si( double* hashrate, char* si_units );
void report_summary_log( BOOL force );

/*
struct thr_info {
        int id;
        pthread_t pth;
        pthread_attr_t attr;
        struct thread_q *q;
        struct cpu_info cpu;
};
*/

struct work_restart {
        volatile uint8_t restart;
        char padding[128 - sizeof(uint8_t)];
};

enum workio_commands {
        WC_GET_WORK,
        WC_SUBMIT_WORK,
};

struct workio_cmd {
        enum workio_commands cmd;
        struct thr_info *thr;
        union {
                struct work *work;
        } u;
};

uint32_t* get_stratum_job_ntime();

enum algos {
        ALGO_NULL,
        ALGO_QUBIT,
        ALGO_SCRYPT,
        ALGO_SHA256D,
        ALGO_SKEIN,
        ALGO_ODO,
        ALGO_COUNT
};
static const char* const algo_names[] = {
        NULL,
        "qubit",
        "scrypt",
        "sha256d",
        "skein",
        "odo",
        "\0"
};

const char* algo_name( enum algos a );


// Shown by --help: only what a home miner needs. --help-all shows `usage`.
static char const usage_short[] = "\
Usage: dgbminer-gpu ALGO ADDRESS [POOL] [OPTIONS]\n\
\n\
  dgbminer-gpu odo dgb1qYOURADDRESS\n\
  dgbminer-gpu qubit dgb1qYOURADDRESS.rig1 stratum+ssl://pool.example.com:4433\n\
\n\
  ALGO      odo, qubit, skein, scrypt or sha256d\n\
  ADDRESS   your DigiByte address; add .name to name this rig on the pool\n\
  POOL      host:port, or a stratum+tcp:// or stratum+ssl:// URL\n\
            (several, comma-separated: the first is primary, the rest backups)\n\
            default: the DigiHash pool, digihash.digibyte.io\n\
            (DigiHash's pool fee is 10%, odo 9.5%; this miner takes no fee)\n\
\n\
Every NVIDIA GPU is used and each one tunes its own batch size.\n\
\n\
Common options:\n\
  -d, --devices=0,2       use only these GPUs (default: all)\n\
  -i, --gpu-intensity=N   fix the batch at 2^N nonces (default: auto)\n\
      --power-limit=PCT   GPU power limit, % of the card's default (administrator)\n\
  -p, --pass=X            pool password, e.g. d=8 to request a difficulty\n\
  -b, --api-bind=PORT     JSON status at http://127.0.0.1:PORT/1/summary\n\
  -c, --config=FILE       read these options from a JSON file\n\
      --benchmark         measure hashrate offline (no pool needed)\n\
      --selftest          check every GPU against the CPU, then exit\n\
      --dry-run           show the pool, user and password, then exit\n\
      --no-gpu            mine on the CPU instead\n\
      --help-all          list every option\n\
";

static char const usage[] = "\
Usage: dgbminer-gpu ALGO ADDRESS [POOL] [OPTIONS]\n\
\n\
  ALGO:     sha256d, scrypt, skein, qubit, odo\n\
  ADDRESS:  your DigiByte address, used as the pool username\n\
            (most pools accept ADDRESS.workername)\n\
  POOL:     host:port, stratum+tcp://host:port or stratum+ssl://host:port\n\
            (solo mining against a local node is not supported)\n\
            default: DigiHash, digihash.digibyte.io, ports\n\
            sha256d 3008, scrypt 3009, skein 3259, qubit 3036, odo 3037\n\
\n\
All options:\n\
 Pool\n\
      --pool=URL        pool: host:port or stratum+tcp:// / stratum+ssl:// URL\n\
                        repeat it, or give POOL as a,b,c, for backup pools\n\
  -o, --url=URL         same as --pool\n\
  -u, --user=USER       pool username (default: ADDRESS)\n\
  -p, --pass=PASS       pool password (default: x)\n\
  -O, --userpass=U:P    username:password\n\
  -r, --retries=N       reconnect attempts before giving up (default: forever)\n\
      --retry-pause=N   seconds between reconnect attempts (default: 10)\n\
  -T, --timeout=N       seconds without pool data before reconnecting (300)\n\
      --no-extranonce   do not send mining.extranonce.subscribe\n\
      --no-redirect     ignore client.reconnect requests to another host\n\
      --stratum-keepalive  keep the connection alive at very high share difficulty\n\
  -f, --diff-factor=N   divide the pool's share difficulty by N\n\
  -m, --diff-multiplier=N  multiply the pool's share difficulty by N\n\
      --max-diff=N      pause while network difficulty is above N\n\
      --testnet         DigiByte testnet (odo key changes daily)\n\
 GPU\n\
  -d, --devices=N[,N..] CUDA devices to use (default: all)\n\
  -i, --gpu-intensity=N[,N..]|auto  batch size 2^N nonces per launch (8-26)\n\
                        default auto: each GPU sizes batches to ~60 ms\n\
      --power-limit=PCT set each GPU's power limit to PCT% (1-100) of its\n\
                        default; needs administrator; put back on exit\n\
      --no-gpu          mine on the CPU (slow; for testing)\n\
  -t, --threads=N       CPU threads with --no-gpu\n\
  -N, --param-n=N       scrypt N (default 1024)\n\
 Run\n\
  -a, --algo=ALGO       odo, qubit, skein, scrypt or sha256d\n\
  -c, --config=FILE     read options from a JSON file (keys = long option names)\n\
  -b, --api-bind=[IP:]PORT  JSON API: GET /1/summary, /1/config (default IP 127.0.0.1)\n\
                        without -b: read-only on 127.0.0.1:4048 if that port is free,\n\
                        so the desktop app can show a miner started here\n\
      --no-api          no API at all\n\
      --api-remote      allow the old text API commands that change settings\n\
      --api-token=T     allow POST /1/pause, /1/resume, /1/pool and /1/quit with the header\n\
                        Authorization: Bearer T (writes are off without it)\n\
      --paused          start with every GPU paused (resume through the API)\n\
      --log-file=FILE   also append the log to FILE (no colours, flushed per line)\n\
      --benchmark       offline hashrate test\n\
      --selftest        check every algo's GPU code against the CPU, then exit\n\
      --list-gpus       print the GPUs, driver and power ranges as JSON, then exit\n\
      --dry-run         print pool, user and password, then exit\n\
      --time-limit=N    exit after N seconds\n\
  -s, --scantime=N      seconds per work unit before refreshing (default 5)\n\
  -q, --quiet           less output\n\
      --no-color        no colours (automatic when output is redirected)\n\
  -D, --debug           debug output\n\
  -P, --protocol-dump   log every stratum message\n\
  -V, --version         version and exit\n\
  -h, --help            common options; --help-all for this list\n\
";

#define HAVE_GETOPT_LONG    1

#ifdef HAVE_GETOPT_LONG
#include "getopt.h"
#else
struct option {
        const char *name;
        int has_arg;
        int *flag;
        int val;
};
#endif


static struct option const options[] = {
        { "algo", 1, NULL, 'a' },
        { "api-bind", 1, NULL, 'b' },
        { "api-remote", 0, NULL, 1030 },
        { "benchmark", 0, NULL, 1005 },
        { "config", 1, NULL, 'c' },
        { "no-color", 0, NULL, 1002 },
        { "debug", 0, NULL, 'D' },
        { "diff-factor", 1, NULL, 'f' },
        { "diff-multiplier", 1, NULL, 'm' },
        { "help", 0, NULL, 'h' },
        { "no-redirect", 0, NULL, 1009 },
        { "no-extranonce", 0, NULL, 1012 },
        { "max-diff", 1, NULL, 1061 },
        { "param-n", 1, NULL, 'N' },
        { "pass", 1, NULL, 'p' },
        { "protocol", 0, NULL, 'P' },
        { "protocol-dump", 0, NULL, 'P' },
        { "quiet", 0, NULL, 'q' },
        { "retries", 1, NULL, 'r' },
        { "retry-pause", 1, NULL, 1025 },
        { "scantime", 1, NULL, 's' },
        { "time-limit", 1, NULL, 1008 },
        { "threads", 1, NULL, 't' },
        { "timeout", 1, NULL, 'T' },
        { "url", 1, NULL, 'o' },
        { "user", 1, NULL, 'u' },
        { "userpass", 1, NULL, 'O' },
        { "stratum-keepalive", 0, NULL, 1029 },
        { "no-gpu", 0, NULL, 1100 },
        { "devices", 1, NULL, 'd' },
        { "odo-test", 0, NULL, 1101 },
        { "gpu-intensity", 1, NULL, 1103 },
        { "testnet", 0, NULL, 1104 },
        { "selftest", 0, NULL, 1105 },
        { "pool", 1, NULL, 1106 },
        { "dry-run", 0, NULL, 1107 },
        { "help-all", 0, NULL, 1108 },
        { "api-token", 1, NULL, 1109 },
        { "no-api", 0, NULL, 1111 },
        { "log-file", 1, NULL, 1112 },
        { "paused", 0, NULL, 1110 },
        { "power-limit", 1, NULL, 1113 },
        { "list-gpus", 0, NULL, 1114 },
        { "version", 0, NULL, 'V' },
        { 0, 0, 0, 0 }
};


#endif /* __MINER_H__ */

