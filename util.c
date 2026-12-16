#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdarg.h>
#include <string.h>
#include <stdbool.h>
#include <inttypes.h>
#include <limits.h>
#include <errno.h>
#include <unistd.h>
#include <jansson.h>
#include "net.h"
#include "sysinfos.c"
#include <time.h>
#include <sys/stat.h>
#include <math.h>
#include <Windows.h>
#include <stdint.h>
#include "bitcoin-config.h"

//#include <syslog.h>
#if defined(WIN32)
#include <winsock2.h>
#include <mstcpip.h>
#include "compat/winansi.h"
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif

#ifndef _MSC_VER
/* dirname() linux/mingw, else in compat.h */
#include <libgen.h>
#endif

#include "elist.h"
#include "algo-gate-api.h"
#include "algo/sha/sha256d.h"
#include "miner.h"


struct header_info {
	char		*lp_path;
	char		*reason;
	char		*stratum_url;
   size_t	content_length;
};

struct data_buffer {
	char			*buf;
	size_t			len;
	size_t			allocated;
	struct header_info	*headers;
};

struct tq_ent {
	void			*data;
	struct list_head	q_node;
};

struct thread_q {
	struct list_head	q;

	BOOL  frozen;

	pthread_mutex_t		mutex;
	pthread_cond_t		cond;
};

BOOL  is_power_of_2( int n ) 
{ 
  while ( n > 1 ) 
  { 
      if ( n % 2 != 0 ) return FALSE; 
      n = n / 2; 
  } 
  return TRUE; 
} 

extern FILE *applog_file;
static void applog_file_write( const char *stamp, const char *fmt, va_list ap );

void applog2( int prio, const char *fmt, ... )
{
   va_list ap;

   va_start(ap, fmt);

#ifdef HAVE_SYSLOG_H
   if (use_syslog) {
      va_list ap2;
      char *buf;
      int len;

      /* custom colors to syslog prio */
      if (prio > LOG_DEBUG) {
         switch (prio) {
            case LOG_BLUE: prio = LOG_NOTICE; break;
         }
      }

      va_copy(ap2, ap);
      len = vsnprintf(NULL, 0, fmt, ap2) + 1;
      va_end(ap2);
      buf = alloca(len);
      if (vsnprintf(buf, len, fmt, ap) >= 0)
         syslog(prio, "%s", buf);
   }
#else
   if (0) {}
#endif
   else {
      const char* color = "";
      char *f;
      int len;
//    struct tm tm;
//    time_t now = time(NULL);
//    localtime_r(&now, &tm);

      switch ( prio )
      {
         case LOG_CRIT:    color = CL_LRD; break;
         case LOG_ERR:     color = CL_RED; break;
         case LOG_WARNING: color = CL_YL2; break;
         case LOG_MAJR:    color = CL_YL2; break;
         case LOG_NOTICE:  color = CL_WHT; break;
         case LOG_INFO:    color = ""; break;
         case LOG_DEBUG:   color = CL_GRY; break;
         case LOG_MINR:    color = CL_YLW; break;
         case LOG_GREEN:   color = CL_GRN; prio = LOG_INFO; break;
         case LOG_BLUE:    color = CL_CYN; prio = LOG_NOTICE; break;
         case LOG_PINK:    color = CL_LMA; prio = LOG_NOTICE; break;
      }
      if (!use_colors)
         color = "";

      if (applog_file) {
         va_list ap2;
         va_copy(ap2, ap);
         applog_file_write("                      ", fmt, ap2);
         va_end(ap2);
      }

      len = 64 + (int) strlen(fmt) + 2;
      f = (char*) malloc(len);
      sprintf(f, "                     %s %s%s\n",
//      sprintf(f, "[%d-%02d-%02d %02d:%02d:%02d]%s %s%s\n",
//         tm.tm_year + 1900,
//         tm.tm_mon + 1,
//         tm.tm_mday,
//         tm.tm_hour,
//         tm.tm_min,
//         tm.tm_sec,
         color,
         fmt,
         use_colors ? CL_N : ""
      );
      if (tui_log_hooked) {
         char buf[2048];
         vsnprintf(buf, sizeof buf, f, ap);
         tui_log_write(buf);
      } else {
         pthread_mutex_lock(&applog_lock);
         vfprintf(stdout, f, ap);   /* atomic write to stdout */
         fflush(stdout);
         pthread_mutex_unlock(&applog_lock);
      }
      free(f);
   }
   va_end(ap);
}


void applog(int prio, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);

#ifdef HAVE_SYSLOG_H
	if (use_syslog) {
		va_list ap2;
		char *buf;
		int len;

		/* custom colors to syslog prio */
		if (prio > LOG_DEBUG) {
			switch (prio) {
				case LOG_BLUE: prio = LOG_NOTICE; break;
			}
		}

		va_copy(ap2, ap);
		len = vsnprintf(NULL, 0, fmt, ap2) + 1;
		va_end(ap2);
		buf = alloca(len);
		if (vsnprintf(buf, len, fmt, ap) >= 0)
			syslog(prio, "%s", buf);
	}
#else
	if (0) {}
#endif
	else {
		const char* color = "";
		char *f;
		int len;
		struct tm tm;
		time_t now = time(NULL);

		localtime_r(&now, &tm);

		switch ( prio )
      {
         case LOG_CRIT:    color = CL_LRD; break;
         case LOG_ERR:     color = CL_RED; break;
			case LOG_WARNING: color = CL_YL2; break;
         case LOG_MAJR:    color = CL_YL2; break;
			case LOG_NOTICE:  color = CL_WHT; break;
			case LOG_INFO:    color = "";     break;
			case LOG_DEBUG:   color = CL_GRY; break;
         case LOG_MINR:    color = CL_YLW; break;
         case LOG_GREEN:   color = CL_GRN; prio = LOG_INFO;  break;
			case LOG_BLUE:    color = CL_CYN; prio = LOG_NOTICE; break;
         case LOG_PINK:    color = CL_LMA; prio = LOG_NOTICE; break;
		}
		if (!use_colors)
			color = "";

		if (applog_file) {
			char stamp[40];
			va_list ap2;
			snprintf(stamp, sizeof stamp, "[%d-%02d-%02d %02d:%02d:%02d] ",
				tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
				tm.tm_hour, tm.tm_min, tm.tm_sec);
			va_copy(ap2, ap);
			applog_file_write(stamp, fmt, ap2);
			va_end(ap2);
		}

		len = 64 + (int) strlen(fmt) + 2;
		f = (char*) malloc(len);
		sprintf(f, "[%d-%02d-%02d %02d:%02d:%02d]%s %s%s\n",
			tm.tm_year + 1900,
			tm.tm_mon + 1,
			tm.tm_mday,
			tm.tm_hour,
			tm.tm_min,
			tm.tm_sec,
			color,
			fmt,
			use_colors ? CL_N : ""
		);
		if (tui_log_hooked) {
			char buf[2048];
			vsnprintf(buf, sizeof buf, f, ap);
			tui_log_write(buf);
		} else {
			pthread_mutex_lock(&applog_lock);
			vfprintf(stdout, f, ap);	/* atomic write to stdout */
			fflush(stdout);
			pthread_mutex_unlock(&applog_lock);
		}
		free(f);
	}
	va_end(ap);
}

void (* volatile log_writer)(const char *line) = NULL;

// --log-file: every log line also goes here, without colours, flushed per
// line so a crash or a power cut loses nothing already logged.
FILE *applog_file = NULL;
static void applog_file_write( const char *stamp, const char *fmt, va_list ap )
{
   pthread_mutex_lock( &applog_lock );
   fputs( stamp, applog_file );
   vfprintf( applog_file, fmt, ap );
   fputc( '\n', applog_file );
   fflush( applog_file );
   pthread_mutex_unlock( &applog_lock );
}
volatile int tui_log_hooked = 0;

void log_sw_err( char* filename, int line_number, char* msg )
{
  applog( LOG_ERR, "SW_ERR: %s:%d, %s", filename, line_number, msg );
}

/* Get default config.json path (will be system specific) */
void get_defconfig_path(char *out, size_t bufsize, char *argv0)
{
	char *cmd = strdup(argv0);
	char *dir = dirname(cmd);
	const char *sep = strstr(dir, "\\") ? "\\" : "/";
	struct stat info = { 0 };
#ifdef WIN32
	snprintf(out, bufsize, "%s\\dgbminergpu\\dgbminergpu.json", getenv("APPDATA"));
#else
	snprintf(out, bufsize, "%s/.dgbminergpu/dgbminergpu.json", getenv("HOME"));
#endif
	if (dir && stat(out, &info) != 0) {
		snprintf(out, bufsize, "%s%sdgbminergpu.json", dir, sep);
	}
	if (stat(out, &info) != 0) {
		out[0] = '\0';
		return;
	}
	out[bufsize - 1] = '\0';
	free(cmd);
}


void format_hashrate(double hashrate, char *output)
{
	char prefix = '\0';

	if (hashrate < 10000) {
		// nop
	}
	else if (hashrate < 1e7) {
		prefix = 'k';
		hashrate *= 1e-3;
	}
	else if (hashrate < 1e10) {
		prefix = 'M';
		hashrate *= 1e-6;
	}
	else if (hashrate < 1e13) {
		prefix = 'G';
		hashrate *= 1e-9;
	}
	else {
		prefix = 'T';
		hashrate *= 1e-12;
	}

	sprintf(
		output,
		prefix ? "%.2f %cH/s" : "%.2f H/s%c",
		hashrate, prefix
	);
}

// For use with MiB etc
void format_number_si( double* n, char* si_units )
{
  if ( *n < 1024*10 )  {  *si_units = 0;   return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'k'; return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'M'; return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'G'; return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'T'; return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'P'; return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'E'; return;  }
  *n /= 1024;
  if ( *n < 1024*10 )  {  *si_units = 'Z'; return;  }
  *n /= 1024;
  *si_units = 'Y';
}


#include <emmintrin.h>
//#include "simd-utils/intrlv.h"
#include "simd-utils/simd-128.h"

void memrev(unsigned char *p, size_t len)
{
   if ( len == 32 )
   {
      __m128i *pv = (__m128i*)p;
      __m128i t = mm128_bswap_128( pv[0] );
      pv[0] =     mm128_bswap_128( pv[1] );   
      pv[1] = t;
   }
   else
   {
      unsigned char c, *q;
      for (q = p + len - 1; p < q; p++, q--) 
      {
         c = *p;
         *p = *q;
         *q = c;
      }
   }
}

void cbin2hex(char *out, const char *in, size_t len)
{
   if (out) {
      unsigned int i;
      for (i = 0; i < len; i++)
         sprintf(out + (i * 2), "%02x", (uint8_t)in[i]);
   }
}

void bin2hex(char *s, const unsigned char *p, size_t len)
{
	for (size_t i = 0; i < len; i++)
		sprintf(s + (i * 2), "%02x", (unsigned int) p[i]);
}

char *abin2hex(const unsigned char *p, size_t len)
{
	char *s = (char*) malloc((len * 2) + 1);
	if (!s)
		return NULL;
	bin2hex(s, p, len);
	return s;
}

char *bebin2hex(const unsigned char *p, size_t len)
{
   char *s = (char*) malloc((len * 2) + 1);
   if (!s)  return NULL;
   for ( size_t i = 0, j = len - 1; i < len; i++, j-- )
      sprintf( s + ( i*2 ), "%02x", (unsigned int) p[ j ] );
   return s;
}

BOOL  hex2bin( unsigned char *p, const char *hexstr, const size_t len )
{
	if( hexstr == NULL )	return FALSE;

	size_t hexstr_len = strlen( hexstr );
	if( ( hexstr_len % 2 ) != 0 )
   {
		applog( LOG_ERR, "hex2bin string truncated" );
		return FALSE;
	}
	size_t bin_len = hexstr_len / 2;
	if ( bin_len > len )
   {
		applog( LOG_ERR, "hex2bin buffer too small" );
		return FALSE;
	}

	memset( p, 0, len );
	size_t i = 0;
	while ( i < hexstr_len )
   {
		char c = hexstr[i];
		unsigned char nibble;
		if      ( c >= '0' && c <= '9' )	 nibble = (c - '0');
		else if ( c >= 'A' && c <= 'F' )	 nibble = ( 10 + (c - 'A') );
		else if ( c >= 'a' && c <= 'f' )	 nibble = ( 10 + (c - 'a') );
		else
      {
			applog( LOG_ERR, "hex2bin invalid hex" );
			return FALSE;
		}
		p[(i / 2)] |= (nibble << ( (1 - (i % 2) ) * 4) );
		i++;
	}

	return TRUE;
}

int varint_encode(unsigned char *p, uint64_t n)
{
	int i;
	if (n < 0xfd) {
		p[0] = (uchar) n;
		return 1;
	}
	if (n <= 0xffff) {
		p[0] = 0xfd;
		p[1] = n & 0xff;
		p[2] = (uchar) (n >> 8);
		return 3;
	}
	if (n <= 0xffffffff) {
		p[0] = 0xfe;
		for (i = 1; i < 5; i++) {
			p[i] = n & 0xff;
			n >>= 8;
		}
		return 5;
	}
	p[0] = 0xff;
	for (i = 1; i < 9; i++) {
		p[i] = n & 0xff;
		n >>= 8;
	}
	return 9;
}

static const char b58digits[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

static BOOL  b58dec(unsigned char *bin, size_t binsz, const char *b58)
{
	size_t i, j;
	uint64_t t;
	uint32_t c;
	uint32_t *outi;
	size_t outisz = (binsz + 3) / 4;
	int rem = binsz % 4;
	uint32_t remmask = 0xffffffff << (8 * rem);
	size_t b58sz = strlen(b58);
	BOOL  rc = FALSE;

	outi = (uint32_t *) calloc(outisz, sizeof(*outi));

	for (i = 0; i < b58sz; ++i) {
		for (c = 0; b58digits[c] != b58[i]; c++)
			if (!b58digits[c])
				goto out;
		for (j = outisz; j--; ) {
			t = (uint64_t)outi[j] * 58 + c;
			c = t >> 32;
			outi[j] = t & 0xffffffff;
		}
		if (c || outi[0] & remmask)
			goto out;
	}

	j = 0;
	switch (rem) {
		case 3:
			*(bin++) = (outi[0] >> 16) & 0xff;
		case 2:
			*(bin++) = (outi[0] >> 8) & 0xff;
		case 1:
			*(bin++) = outi[0] & 0xff;
			++j;
		default:
			break;
	}
	for (; j < outisz; ++j) {
		be32enc((uint32_t *)bin, outi[j]);
		bin += sizeof(uint32_t);
	}

	rc = TRUE;
out:
	free(outi);
	return rc;
}

static int b58check(unsigned char *bin, size_t binsz, const char *b58)
{
	unsigned char buf[32];
	int i;

	sha256d(buf, bin, (int) (binsz - 4));
	if (memcmp(&bin[binsz - 4], buf, 4))
		return -1;

	/* Check number of zeros is correct AFTER verifying checksum
	 * (to avoid possibility of accessing the string beyond the end) */
	for (i = 0; bin[i] == '\0' && b58[i] == '1'; ++i);
	if (bin[i] == '\0' || b58[i] == '1')
		return -3;

	return bin[0];
}

BOOL  jobj_binary(const json_t *obj, const char *key, void *buf, size_t buflen)
{
	const char *hexstr;
	json_t *tmp;

	tmp = json_object_get(obj, key);
	if (unlikely(!tmp)) {
		applog(LOG_ERR, "JSON key '%s' not found", key);
		return FALSE;
	}
	hexstr = json_string_value(tmp);
	if (unlikely(!hexstr)) {
		applog(LOG_ERR, "JSON key '%s' is not a string", key);
		return FALSE;
	}
	if (!hex2bin((uchar*) buf, hexstr, buflen))
		return FALSE;

	return TRUE;
}

static uint32_t bech32_polymod_step(uint32_t pre) {
    uint8_t b = pre >> 25;
    return ((pre & 0x1FFFFFF) << 5) ^
        (-((b >> 0) & 1) & 0x3b6a57b2UL) ^
        (-((b >> 1) & 1) & 0x26508e6dUL) ^
        (-((b >> 2) & 1) & 0x1ea119faUL) ^
        (-((b >> 3) & 1) & 0x3d4233ddUL) ^
        (-((b >> 4) & 1) & 0x2a1462b3UL);
}

static const int8_t bech32_charset_rev[128] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    15, -1, 10, 17, 21, 20, 26, 30,  7,  5, -1, -1, -1, -1, -1, -1,
    -1, 29, -1, 24, 13, 25,  9,  8, 23, -1, 18, 22, 31, 27, 19, -1,
     1,  0,  3, 16, 11, 28, 12, 14,  6,  4,  2, -1, -1, -1, -1, -1,
    -1, 29, -1, 24, 13, 25,  9,  8, 23, -1, 18, 22, 31, 27, 19, -1,
     1,  0,  3, 16, 11, 28, 12, 14,  6,  4,  2, -1, -1, -1, -1, -1
};

static BOOL  bech32_decode(char *hrp, uint8_t *data, size_t *data_len, const char *input) {
    uint32_t chk = 1;
    size_t i;
    size_t input_len = strlen(input);
    size_t hrp_len;
    int have_lower = 0, have_upper = 0;
    if (input_len < 8 || input_len > 90) {
        return FALSE;
    }
    *data_len = 0;
    while (*data_len < input_len && input[(input_len - 1) - *data_len] != '1') {
        ++(*data_len);
    }
    hrp_len = input_len - (1 + *data_len);
    if (1 + *data_len >= input_len || *data_len < 6) {
        return FALSE;
    }
    *(data_len) -= 6;
    for (i = 0; i < hrp_len; ++i) {
        int ch = input[i];
        if (ch < 33 || ch > 126) {
            return FALSE;
        }
        if (ch >= 'a' && ch <= 'z') {
            have_lower = 1;
        } else if (ch >= 'A' && ch <= 'Z') {
            have_upper = 1;
            ch = (ch - 'A') + 'a';
        }
        hrp[i] = ch;
        chk = bech32_polymod_step(chk) ^ (ch >> 5);
    }
    hrp[i] = 0;
    chk = bech32_polymod_step(chk);
    for (i = 0; i < hrp_len; ++i) {
        chk = bech32_polymod_step(chk) ^ (input[i] & 0x1f);
    }
    ++i;
    while (i < input_len) {
        int v = (input[i] & 0x80) ? -1 : bech32_charset_rev[(int)input[i]];
        if (input[i] >= 'a' && input[i] <= 'z') have_lower = 1;
        if (input[i] >= 'A' && input[i] <= 'Z') have_upper = 1;
        if (v == -1) {
            return FALSE;
        }
        chk = bech32_polymod_step(chk) ^ v;
        if (i + 6 < input_len) {
            data[i - (1 + hrp_len)] = v;
        }
        ++i;
    }
    if (have_lower && have_upper) {
        return FALSE;
    }
    return chk == 1;
}

static BOOL  convert_bits(uint8_t *out, size_t *outlen, int outbits, const uint8_t *in, size_t inlen, int inbits, int pad) {
    uint32_t val = 0;
    int bits = 0;
    uint32_t maxv = (((uint32_t)1) << outbits) - 1;
    while (inlen--) {
        val = (val << inbits) | *(in++);
        bits += inbits;
        while (bits >= outbits) {
            bits -= outbits;
            out[(*outlen)++] = (val >> bits) & maxv;
        }
    }
    if (pad) {
        if (bits) {
            out[(*outlen)++] = (val << (outbits - bits)) & maxv;
        }
    } else if (((val << (outbits - bits)) & maxv) || bits >= inbits) {
        return FALSE;
    }
    return TRUE;
}

static BOOL  segwit_addr_decode(int *witver, uint8_t *witdata, size_t *witdata_len, const char *addr) {
    uint8_t data[84];
    char hrp_actual[84];
    size_t data_len;
    if (!bech32_decode(hrp_actual, data, &data_len, addr)) return FALSE;
    if (data_len == 0 || data_len > 65) return FALSE;
    if (data[0] > 16) return FALSE;
    *witdata_len = 0;
    if (!convert_bits(witdata, witdata_len, 8, data + 1, data_len - 1, 5, 0)) return FALSE;
    if (*witdata_len < 2 || *witdata_len > 40) return FALSE;
    if (data[0] == 0 && *witdata_len != 20 && *witdata_len != 32) return FALSE;
    *witver = data[0];
    return TRUE;
}

static size_t bech32_to_script(uint8_t *out, size_t outsz, const char *addr) {
    uint8_t witprog[40];
    size_t witprog_len;
    int witver;

    if (!segwit_addr_decode(&witver, witprog, &witprog_len, addr))
        return 0;
    if (outsz < witprog_len + 2)
        return 0;
    out[0] = witver ? (0x50 + witver) : 0;
    out[1] = witprog_len;
    memcpy(out + 2, witprog, witprog_len);

   if ( opt_debug )
      applog( LOG_INFO, "Coinbase address uses Bech32 coding");

    return witprog_len + 2;
}

size_t address_to_script( unsigned char *out, size_t outsz, const char *addr )
{
	unsigned char addrbin[ 26/*pk_buffer_size_max*/ ];
	int addrver;
	size_t rv;

	if ( !b58dec( addrbin, outsz, addr ) )
		return bech32_to_script( out, outsz, addr );

   addrver = b58check( addrbin, outsz, addr );
   if ( addrver < 0 )
		return 0;

   if ( opt_debug )
      applog( LOG_INFO, "Coinbase address uses B58 coding");

   switch ( addrver )
   {
		case 5:    /* Bitcoin script hash */
		case 196:  /* Testnet script hash */
			if ( outsz < ( rv = 23 ) )
				return rv;
			out[ 0] = 0xa9;  /* OP_HASH160 */
			out[ 1] = 0x14;  /* push 20 bytes */
			memcpy( &out[2], &addrbin[1], 20 );
			out[22] = 0x87;  /* OP_EQUAL */
			return rv;
		default:
			if (outsz < (rv = 25))
				return rv;
			out[ 0] = 0x76;  /* OP_DUP */
			out[ 1] = 0xa9;  /* OP_HASH160 */
			out[ 2] = 0x14;  /* push 20 bytes */
			memcpy( &out[3], &addrbin[1], 20 );
			out[23] = 0x88;  /* OP_EQUALVERIFY */
			out[24] = 0xac;  /* OP_CHECKSIG */
			return rv;
	}
}

/* Subtract the `struct timeval' values X and Y,
   storing the result in RESULT.
   Return 1 if the difference is negative, otherwise 0.  */
int timeval_subtract(struct timeval *result, struct timeval *x,
	struct timeval *y)
{
	/* Perform the carry for the later subtraction by updating Y. */
	if (x->tv_usec < y->tv_usec) {
		int nsec = (y->tv_usec - x->tv_usec) / 1000000 + 1;
		y->tv_usec -= 1000000 * nsec;
		y->tv_sec += nsec;
	}
	if (x->tv_usec - y->tv_usec > 1000000) {
		int nsec = (x->tv_usec - y->tv_usec) / 1000000;
		y->tv_usec += 1000000 * nsec;
		y->tv_sec -= nsec;
	}

	/* Compute the time remaining to wait.
	 * `tv_usec' is certainly positive. */
	result->tv_sec = x->tv_sec - y->tv_sec;
	result->tv_usec = x->tv_usec - y->tv_usec;

	/* Return 1 if result is negative. */
	return x->tv_sec < y->tv_sec;
}

// Deprecated
BOOL  fulltest( const uint32_t *hash, const uint32_t *target )
{
	int i;
	BOOL  rc = TRUE;
	
	for ( i = 7; i >= 0; i-- )
   {
		if ( hash[i] > target[i] )
      {
			rc = FALSE;
			break;
		}
		if ( hash[i] < target[i] )
      {
			rc = TRUE;
			break;
		}
	}

	if ( opt_debug )
   {
		uint32_t hash_be[8], target_be[8];
		char hash_str[65], target_str[65];
		
		for ( i = 0; i < 8; i++ )
      {
			be32enc( hash_be + i, hash[7 - i] );
			be32enc( target_be + i, target[7 - i] );
		}
		bin2hex( hash_str, (unsigned char *)hash_be, 32 );
		bin2hex( target_str, (unsigned char *)target_be, 32 );

		applog( LOG_DEBUG, "DEBUG: %s\nHash:   %s\nTarget: %s",
                         rc ? "hash <= target"
			                   : "hash > target (false positive)",
	                      hash_str, target_str );
	}
	return rc;
}

// Mathmatically the difficulty is simply the reciprocal of the hash: d = 1/h.
// Both are real numbers but the hash (target) is represented as a 256 bit
// fixed point number with the upper 32 bits representing the whole integer
// part and the lower 224 bits representing the fractional part:
//   target[ 255:224 ] = trunc( 1/diff )
//   target[ 223:  0 ] = frac( 1/diff )
//
// The 256 bit hash is exact but any floating point representation is not.
// Stratum provides the target difficulty as double precision, inexcact,
// which must be converted to a hash target. The converted hash target will
// likely be less precise due to inexact input and conversion error.
// On the other hand getwork provides a 256 bit hash target which is exact.
//
// How much precision is needed?
//
// 128 bit types are implemented in software by the compiler on 64 bit
// hardware resulting in lower performance and more error than would be
// expected with a hardware 128 bit implementaion.
// Float80 exploits the internals of the FP unit which provide a 64 bit
// mantissa in an 80 bit register with hardware rounding. When the destination
// is double the data is rounded to float64 format. Long double returns all
// 80 bits without rounding and including any accumulated computation error.
// Float80 does not fit efficiently in memory.
//
// Significant digits:
// 256 bit hash: 76     
// float:         7     (float32, 80 bits with rounding to 32 bits)
// double:       15     (float64, 80 bits with rounding to 64 bits)
// long double:  19     (float80, 80 bits with no rounding)
// __float128:   33     (128 bits with no rounding)
// uint32_t:      9
// uint64_t:     19
// uint128_t     38
//
// The concept of significant digits doesn't apply to the 256 bit hash
// representation. It's fixed point making leading zeros significant,
// limiting its range and precision due to fewer zon-zero significant digits.
//
// Doing calculations with float128 and uint128 increases precision for
// target_to_diff, but doesn't help with stratum diff being limited to
// double precision. Is the extra precision really worth the extra cost?
// With float128 the error rate is 1/1e33 compared with 1/1e15 for double.
// For double that's 1 error in every petahash with a very low difficulty,
// not a likely situation. With higher difficulty effective precision
// increases.
//
// Unfortunately I can't get float128 to work so long double (float80) is
// as precise as it gets.
// All calculations will be done using long double then converted to double.
// This prevents introducing significant new error while taking advantage
// of HW rounding.

#if defined(GCC_INT128)

void diff_to_hash( uint32_t *target, const double diff )
{
  uint128_t *targ = (uint128_t*)target;
  register long double m = 1. / diff;
//  targ[0] = 0;
  targ[0] = -1;
  targ[1] = (uint128_t)( m * exp96 );
}

double hash_to_diff( const void *target )
{
   const uint128_t *targ = (const uint128_t*)target;
   register long double m = ( (long double)targ[1] / exp96 );
//                        + ( (long double)targ[0] / exp160 );
   return (double)( 1. / m );
}

inline BOOL  valid_hash( const void *hash, const void *target )
{
   const uint128_t *h = (const uint128_t*)hash;
   const uint128_t *t = (const uint128_t*)target;
   if ( h[1] > t[1] ) return FALSE;
   if ( h[1] < t[1] ) return TRUE;
   if ( h[0] > t[0] ) return FALSE;
   return TRUE;
}

#else

void diff_to_hash( uint32_t *target, const double diff )
{
  uint64_t *targ = (uint64_t*)target;
  register long double m = ( 1. / diff ) * exp32;
//  targ[1] = targ[0] = 0;
  targ[1] = targ[0] = -1;
  targ[3] = (uint64_t)m;
  targ[2] = (uint64_t)( ( m - (long double)targ[3] ) * exp64 );
}

double hash_to_diff( const void *target )
{
   const uint64_t *targ = (const uint64_t*)target;
   register long double m = ( (long double)targ[3] / exp32 )
                          + ( (long double)targ[2] / exp96 );
   return (double)( 1. / m );
}

BOOL  valid_hash( const void *hash, const void *target )
{
   const uint64_t *h = (const uint64_t*)hash;
   const uint64_t *t = (const uint64_t*)target;
   if ( h[3] > t[3] ) return FALSE;
   if ( h[3] < t[3] ) return TRUE;
   if ( h[2] > t[2] ) return FALSE;
   if ( h[2] < t[2] ) return TRUE;
   if ( h[1] > t[1] ) return FALSE;
   if ( h[1] < t[1] ) return TRUE;
   if ( h[0] > t[0] ) return FALSE;
   return TRUE;
}

#endif 

typedef long long uint128_t;

inline double nbits_to_diff( uint32_t nbits )
{
   long double diff;
   uint32_t shift = nbits & 0xff;
   uint32_t bits = bswap_32( nbits ) & 0x00ffffff;
   int shift_off = (int)shift - 29;

   // diff = ( (2**16 -1) / ( 256**shift_off * bits )
   // With uint128 byte shift is good for 16 <= shift <= 41. As unlikely
   // as this may seem necessary, check just in case.

   if ( shift_off >= -13 && shift_off <= 12 ) 
   {  // fast
      if ( shift_off == 0 )
         diff = (long double)0xffff / (long double)bits;
      else if ( shift_off < 0 )   // shift < 29
         diff = (long double)( (uint128_t)0xffff << ( (-shift_off) *8 ) ) 
              / (long double)bits;
      else // ( shift_off > 0 )   // shift > 29
         diff =   (long double)0xffff
                / (long double)( (uint128_t)bits << ( shift_off*8 ) );  
   }
   else
   {  // slow
      int m;
      diff = 0.;
      for ( m = shift; m < 29; m++ )    diff *= 256.0;
      for ( m = 29; m < shift; m++ )    diff /= 256.0;
   }

   if ( opt_debug )
      applog( LOG_INFO, "nbits %08x: shift %u(%d), bits %06x, diff %8g",
                         nbits, shift, shift_off, bits, (double)diff );

   return (double)diff;
}

static BOOL  send_line( struct stratum_ctx *sctx, char *s )
{
	int len = (int) strlen(s);
	s[len++] = '\n';
	return sctx->conn && net_send( sctx->conn, s, len ) == 0;
}

BOOL  stratum_send_line(struct stratum_ctx *sctx, char *s)
{
	BOOL  ret = FALSE;

	if (opt_protocol)
		applog(LOG_DEBUG, "> %s", s);

	pthread_mutex_lock(&sctx->sock_lock);
	ret = send_line( sctx, s );
	pthread_mutex_unlock(&sctx->sock_lock);

	return ret;
}

BOOL  stratum_socket_full(struct stratum_ctx *sctx, int timeout)
{
	return strlen(sctx->sockbuf) || net_readable(sctx->conn, timeout);
}

#define RBUFSIZE 2048
#define RECVSIZE (RBUFSIZE - 4)

static void stratum_buffer_append(struct stratum_ctx *sctx, const char *s)
{
	size_t old, n;

	old = strlen(sctx->sockbuf);
	n = old + strlen(s) + 1;
	if (n >= sctx->sockbuf_size) {
		sctx->sockbuf_size = n + (RBUFSIZE - (n % RBUFSIZE));
		sctx->sockbuf = (char*) realloc(sctx->sockbuf, sctx->sockbuf_size);
	}
	strcpy(sctx->sockbuf + old, s);
}

char *stratum_recv_line(struct stratum_ctx *sctx)
{
	ssize_t len, buflen;
	char *tok, *sret = NULL;

	if (!strstr(sctx->sockbuf, "\n")) {
		BOOL  ret = TRUE;
		time_t rstart;

		time(&rstart);
		if (!net_readable(sctx->conn, 60)) {
			applog(LOG_WARNING, "stratum_recv_line timed out");
			goto out;
		}
		do {
			char s[RBUFSIZE];
			const int n = net_recv(sctx->conn, s, RECVSIZE);
			if (n <= 0) {
				ret = FALSE;
				break;
			}
			s[n] = '\0';
			stratum_buffer_append(sctx, s);
		} while (time(NULL) - rstart < 60 && !strstr(sctx->sockbuf, "\n"));

		if (!ret) {
			applog(LOG_WARNING, "stratum_recv_line failed");
			goto out;
		}
	}

	buflen = (ssize_t) strlen(sctx->sockbuf);
	tok = strtok(sctx->sockbuf, "\n");
	if (!tok) {
		applog(LOG_ERR, "stratum_recv_line failed to parse a newline-terminated string");
		goto out;
	}
	sret = strdup(tok);
	len = (ssize_t) strlen(sret);

	if (buflen > len + 1)
		memmove(sctx->sockbuf, sctx->sockbuf + len + 1, buflen - len + 1);
	else
		sctx->sockbuf[0] = '\0';

out:
	if (sret && opt_protocol)
		applog(LOG_DEBUG, "< %s", sret);
	return sret;
}

// Split "stratum+tcp://host:port[/...]" (or stratum+ssl://, stratum+tcps://)
// into host, port and TLS flag. IPv6 hosts are written [addr]:port.
static BOOL  stratum_parse_url(const char *url, char *host, size_t hostlen,
                               int *port, int *tls)
{
	const char *p = strstr(url, "://");
	*tls = p && (strncasecmp(url, "stratum+ssl", 11) == 0
	          || strncasecmp(url, "stratum+tcps", 12) == 0);
	p = p ? p + 3 : url;
	const char *at = strchr(p, '@');            // user:pass@host (legacy form)
	if (at) p = at + 1;

	const char *colon;
	size_t hl;
	if (*p == '[') {
		const char *rb = strchr(p, ']');
		if (!rb) return FALSE;
		p++;
		hl = (size_t)(rb - p);
		colon = (rb[1] == ':') ? rb + 1 : NULL;
	} else {
		colon = strchr(p, ':');
		const char *slash = strchr(p, '/');
		hl = colon ? (size_t)(colon - p) : (slash ? (size_t)(slash - p) : strlen(p));
	}
	if (hl == 0 || hl >= hostlen || !colon) return FALSE;
	memcpy(host, p, hl);
	host[hl] = '\0';
	*port = atoi(colon + 1);
	return *port > 0 && *port < 65536;
}

BOOL  stratum_connect(struct stratum_ctx *sctx, const char *url)
{
	char host[256], err[160];
	int port, tls;

	if (!stratum_parse_url(url, host, sizeof(host), &port, &tls)) {
		applog(LOG_ERR, "Invalid pool URL: %s", url);
		return FALSE;
	}

	pthread_mutex_lock(&sctx->sock_lock);
	if (sctx->conn) {
		net_close(sctx->conn);
		sctx->conn = NULL;
	}
	if (!sctx->sockbuf) {
		sctx->sockbuf = (char*) calloc(RBUFSIZE, 1);
		sctx->sockbuf_size = RBUFSIZE;
	}
	sctx->sockbuf[0] = '\0';
	pthread_mutex_unlock(&sctx->sock_lock);
	if (url != sctx->url) {
		free(sctx->url);
		sctx->url = strdup(url);
	}

	net_conn *c = net_connect(host, port, tls, err, sizeof(err));
	if (!c) {
		applog(LOG_ERR, "Stratum connection to %s:%d failed: %s", host, port, err);
		return FALSE;
	}
	pthread_mutex_lock(&sctx->sock_lock);
	sctx->conn = c;
	pthread_mutex_unlock(&sctx->sock_lock);
	return TRUE;
}

// Can we open a connection to this pool right now? Used to notice when the
// primary pool is back while mining on a backup. Does not touch sctx.
BOOL  stratum_probe(const char *url)
{
	char host[256], err[160];
	int port, tls;
	if (!stratum_parse_url(url, host, sizeof(host), &port, &tls)) return FALSE;
	net_conn *c = net_connect(host, port, tls, err, sizeof(err));
	if (!c) return FALSE;
	net_close(c);
	return TRUE;
}

void stratum_disconnect(struct stratum_ctx *sctx)
{
	pthread_mutex_lock(&sctx->sock_lock);
	if (sctx->conn) {
		net_close(sctx->conn);
		sctx->conn = NULL;
		sctx->sockbuf[0] = '\0';
	}
	pthread_mutex_unlock(&sctx->sock_lock);
}

static const char *get_stratum_session_id(json_t *val)
{
	json_t *arr_val;
	int i, n;

	arr_val = json_array_get(val, 0);
	if (!arr_val || !json_is_array(arr_val))
		return NULL;
	n = (int) json_array_size(arr_val);
	for (i = 0; i < n; i++) {
		const char *notify;
		json_t *arr = json_array_get(arr_val, i);

		if (!arr || !json_is_array(arr))
			break;
		notify = json_string_value(json_array_get(arr, 0));
		if (!notify)
			continue;
		if (!strcasecmp(notify, "mining.notify"))
			return json_string_value(json_array_get(arr, 1));
	}
	return NULL;
}

static BOOL  stratum_parse_extranonce(struct stratum_ctx *sctx, json_t *params, int pndx)
{
	const char* xnonce1;
	int xn2_size;

	xnonce1 = json_string_value(json_array_get(params, pndx));
	if (!xnonce1) {
		applog(LOG_ERR, "Failed to get extranonce1");
		goto out;
	}
	xn2_size = (int) json_integer_value(json_array_get(params, pndx+1));
	if (!xn2_size) {
		applog(LOG_ERR, "Failed to get extranonce2_size");
		goto out;
	}
	if (xn2_size < 2 || xn2_size > 16) {
		applog(LOG_INFO, "Failed to get valid n2size in parse_extranonce");
		goto out;
	}

	pthread_mutex_lock(&sctx->work_lock);
	if (sctx->xnonce1)
		free(sctx->xnonce1);
	sctx->xnonce1_size = strlen(xnonce1) / 2;
	sctx->xnonce1 = (uchar*) calloc(1, sctx->xnonce1_size);
	if (unlikely(!sctx->xnonce1)) {
		applog(LOG_ERR, "Failed to alloc xnonce1");
		pthread_mutex_unlock(&sctx->work_lock);
		goto out;
	}
	hex2bin(sctx->xnonce1, xnonce1, sctx->xnonce1_size);
	sctx->xnonce2_size = xn2_size;
	pthread_mutex_unlock(&sctx->work_lock);

   if ( !opt_quiet ) /* pool dynamic change */
      applog( LOG_INFO, "Stratum extranonce1 0x%s, extranonce2 size %d",
         xnonce1, xn2_size);

	return TRUE;
out:
	return FALSE;
}

BOOL  stratum_subscribe(struct stratum_ctx *sctx)
{
	char *s, *sret = NULL;
	const char *sid;
	json_t *val = NULL, *res_val, *err_val;
	json_error_t err;
	BOOL  ret = FALSE, retry = FALSE;

start:
	s = (char*) malloc(128 + (sctx->session_id ? strlen(sctx->session_id) : 0));
	if (retry)
		sprintf(s, "{\"id\": 1, \"method\": \"mining.subscribe\", \"params\": []}");
	else if (sctx->session_id)
		sprintf(s, "{\"id\": 1, \"method\": \"mining.subscribe\", \"params\": [\"" USER_AGENT "\", \"%s\"]}", sctx->session_id);
	else
		sprintf(s, "{\"id\": 1, \"method\": \"mining.subscribe\", \"params\": [\"" USER_AGENT "\"]}");

	if (!stratum_send_line(sctx, s)) {
		applog(LOG_ERR, "stratum_subscribe send failed");
		goto out;
	}

	if (!net_readable(sctx->conn, 30)) {
		applog(LOG_ERR, "stratum_subscribe timed out");
		goto out;
	}

	sret = stratum_recv_line(sctx);
	if (!sret)
		goto out;

	val = JSON_LOADS(sret, &err);
	free(sret);
	if (!val) {
		applog(LOG_ERR, "JSON decode failed(%d): %s", err.line, err.text);
		goto out;
	}

	res_val = json_object_get(val, "result");
	err_val = json_object_get(val, "error");

	if (!res_val || json_is_null(res_val) ||
	    (err_val && !json_is_null(err_val))) {
		if (opt_debug || retry) {
			free(s);
			if (err_val)
				s = json_dumps(err_val, JSON_INDENT(3));
			else
				s = strdup("(unknown reason)");
			applog(LOG_ERR, "JSON-RPC call failed: %s", s);
		}
		goto out;
	}

	sid = get_stratum_session_id(res_val);
	if (opt_debug && sid)
		applog(LOG_DEBUG, "Stratum session id: %s", sid);

	pthread_mutex_lock(&sctx->work_lock);
	if (sctx->session_id)
		free(sctx->session_id);
	sctx->session_id = sid ? strdup(sid) : NULL;
	sctx->next_diff = 1.0;
	pthread_mutex_unlock(&sctx->work_lock);

	// sid is param 1, extranonce params are 2 and 3
	if (!stratum_parse_extranonce(sctx, res_val, 1)) {
		goto out;
	}

	ret = TRUE;

out:
	free(s);
	if (val)
		json_decref(val);

	if (!ret) {
		if (sret && !retry) {
			retry = TRUE;
			goto start;
		}
	}

	return ret;
}

BOOL  stratum_authorize(struct stratum_ctx *sctx, const char *user, const char *pass)
{
	json_t *val = NULL, *res_val, *err_val;
	char *s, *sret;
	json_error_t err;
	BOOL  ret = FALSE;

	s = (char*) malloc(80 + strlen(user) + strlen(pass));
	sprintf(s, "{\"id\": 2, \"method\": \"mining.authorize\", \"params\": [\"%s\", \"%s\"]}",
			user, pass);

	if (!stratum_send_line(sctx, s))
		goto out;

	while (1) {
		sret = stratum_recv_line(sctx);
		if (!sret)
			goto out;
		if (!stratum_handle_method(sctx, sret))
			break;
		free(sret);
	}

	val = JSON_LOADS(sret, &err);
	free(sret);
	if (!val) {
		applog(LOG_ERR, "JSON decode failed(%d): %s", err.line, err.text);
		goto out;
	}

	res_val = json_object_get(val, "result");
	err_val = json_object_get(val, "error");

	if (!res_val || json_is_false(res_val) ||
	    (err_val && !json_is_null(err_val)))  {
		applog(LOG_ERR, "Stratum authentication failed");
		goto out;
	}

	ret = TRUE;

	if ( !opt_extranonce )
		goto out;

	// subscribe to extranonce (optional)
	sprintf(s, "{\"id\": 3, \"method\": \"mining.extranonce.subscribe\", \"params\": []}");

	if ( !stratum_send_line( sctx, s ) )
		goto out;

	if ( !net_readable( sctx->conn, 3 ) )
   {
      applog( LOG_WARNING, "Extranonce disabled, subscribe timed out" );
		opt_extranonce = FALSE;
      goto out;
	}

	sret = stratum_recv_line( sctx );
	if ( sret )
   {
		json_t *extra = JSON_LOADS( sret, &err );
		if ( !extra )
      {
			applog(LOG_WARNING, "JSON decode failed(%d): %s", err.line, err.text);
		}
      else
      {
			if ( json_integer_value(json_object_get( extra, "id" ) ) != 3 )
         {
				// we receive a standard method if extranonce is ignored
				if ( !stratum_handle_method( sctx, sret ) )
					applog( LOG_WARNING, "Stratum answer id is not correct!" );
			}
         else
         {
            res_val = json_object_get( extra, "result" );
			   if ( opt_debug && ( !res_val || json_is_false( res_val ) ) )
				   applog( LOG_DEBUG,
                       "Method extranonce.subscribe is not supported" );
         }
         json_decref( extra );
		}
		free(sret);
	}

out:
	free(s);
	if (val)
		json_decref(val);

	return ret;
}

BOOL  stratum_suggest_difficulty( struct stratum_ctx *sctx, double diff )
{
   char *s;
   s = (char*) malloc( 80 );
   BOOL  rc = TRUE;

   // response is handled seperately, what ID?
   sprintf( s, "{\"id\": 1, \"method\": \"mining.suggest_difficulty\", \"params\": [\"%f\"]}", diff );
   if ( !stratum_send_line( sctx, s ) )
   {
      applog(LOG_WARNING,"stratum.suggest_difficulty send failed");
      rc = FALSE;
   } 
   free ( s );
   return rc;
}



/**
 * Extract bloc height     L H... here len=3, height=0x1333e8
 * "...0000000000ffffffff2703e83313062f503253482f043d61105408"
 */
static uint32_t getblocheight(struct stratum_ctx *sctx)
{
	uint32_t height = 0;
	uint8_t hlen = 0, *p, *m;

	// find 0xffff tag
	p = (uint8_t*) sctx->job.coinbase + 32;
   m = p + sctx->job.coinbase_size - 32 - 2;
//   m = p + 128;
	while (*p != 0xff && p < m) p++;
	while (*p == 0xff && p < m) p++;
	if (*(p-1) == 0xff && *(p-2) == 0xff) {
		p++; hlen = *p;
		p++; height = le16dec(p);
		p += 2;
		switch (hlen) {
			case 4:
				height += 0x10000UL * le16dec(p);
				break;
			case 3:
				height += 0x10000UL * (*p);
				break;
		}
	}
	return height;
}

static BOOL  stratum_notify(struct stratum_ctx *sctx, json_t *params)
{
	const char *job_id, *prevhash, *coinb1, *coinb2, *version, *nbits, *stime;
   const char *finalsaplinghash = NULL;
   const char *denom10 = NULL, *denom100 = NULL, *denom1000 = NULL,
              *denom10000 = NULL, *prooffullnode = NULL;
   const char *extradata = NULL;
	size_t coinb1_size, coinb2_size;
	BOOL  clean, ret = FALSE;
	int merkle_count, i, p = 0;
	json_t *merkle_arr;
	uchar **merkle = NULL;
	int jsize = json_array_size(params);
   BOOL  has_claim = ( 1 == 2 );
   BOOL  has_roots = ( 1 == 2 );
   BOOL  is_veil  = ( 1 == 2L );

   job_id = json_string_value(json_array_get(params, p++));
	prevhash = json_string_value(json_array_get(params, p++));
   if ( has_claim )
   {
       extradata = json_string_value(json_array_get(params, p++));
       if ( !extradata || strlen( extradata ) != 64 ) 
       {
           applog(LOG_ERR, "Stratum notify: invalid claim parameter");
           goto out;
       }
   }
   else if ( has_roots )
   {
       extradata = json_string_value(json_array_get(params, p++));
       if ( !extradata || strlen( extradata ) != 128 )
       {
           applog(LOG_ERR, "Stratum notify: invalid UTXO root parameter");
           goto out;
       }
   }
   if ( is_veil )
   {
      denom10 = json_string_value(json_array_get(params, p++));
      denom100 = json_string_value(json_array_get(params, p++));
      denom1000 = json_string_value(json_array_get(params, p++));
      denom10000 = json_string_value(json_array_get(params, p++));
      prooffullnode = json_string_value(json_array_get(params, p++));
   }

	coinb1 = json_string_value(json_array_get(params, p++));
	coinb2 = json_string_value(json_array_get(params, p++));
	merkle_arr = json_array_get(params, p++);
	if (!merkle_arr || !json_is_array(merkle_arr))
		goto out;
	merkle_count = (int) json_array_size(merkle_arr);
	version = json_string_value(json_array_get(params, p++));
	nbits = json_string_value(json_array_get(params, p++));
	stime = json_string_value(json_array_get(params, p++));
	clean = json_is_true(json_array_get(params, p)); p++;
   
	if (!job_id || !prevhash || !coinb1 || !coinb2 || !version || !nbits || !stime ||
	    strlen(prevhash) != 64 || strlen(version) != 8 ||
	    strlen(nbits) != 8 || strlen(stime) != 8) {
		applog(LOG_ERR, "Stratum notify: invalid parameters");
		goto out;
	}

   hex2bin( sctx->job.version, version, 4 );

   if ( opt_sapling )
   {
      finalsaplinghash = json_string_value( json_array_get( params, 9 ) );
      if ( !finalsaplinghash || strlen(finalsaplinghash) != 64 )
      {
         applog( LOG_ERR, "Stratum notify: invalid sapling parameters" );
         goto out;
      }
   }
   
   if ( is_veil )
   {
      if ( !denom10 || !denom100 || !denom1000 || !denom10000
        || !prooffullnode || strlen(denom10) != 64 || strlen(denom100) != 64
        || strlen(denom1000) != 64 || strlen(denom10000) != 64
        || strlen(prooffullnode) != 64 )
      {
         applog(LOG_ERR, "Stratum notify: invalid veil parameters");
         goto out;
      }
   }

   pthread_mutex_lock( &sctx->work_lock );

   if ( merkle_count )
   {
      if ( merkle_count > sctx->job.merkle_buf_size )
      {
         for ( i = 0; i < sctx->job.merkle_count; i++ )
            free( sctx->job.merkle[i] );
         free( sctx->job.merkle );

         merkle = (uchar**) malloc( merkle_count * sizeof(char *) );
         for ( i = 0; i < merkle_count; i++ )
            merkle[i] = (uchar*) malloc( 32 );
         sctx->job.merkle_buf_size = merkle_count;
         sctx->job.merkle = merkle;
      }

      for ( i = 0; i < merkle_count; i++ )
      {
         const char *s = json_string_value( json_array_get( merkle_arr, i ) );
         if ( !s || strlen(s) != 64 )
         {
            for ( int j = sctx->job.merkle_buf_size; j > 0; j-- )
               free( sctx->job.merkle[i] );
            free( sctx->job.merkle );
            sctx->job.merkle_count =
            sctx->job.merkle_buf_size = 0;
            pthread_mutex_unlock( &sctx->work_lock );
            applog( LOG_ERR, "Stratum notify: invalid Merkle branch" );
            goto out;
         }
         hex2bin( sctx->job.merkle[i], s, 32 );
      }   
   }
   sctx->job.merkle_count = merkle_count;         

	coinb1_size = strlen( coinb1 ) / 2;
	coinb2_size = strlen( coinb2 ) / 2;
	sctx->job.coinbase_size = coinb1_size + sctx->xnonce1_size +
	                          sctx->xnonce2_size + coinb2_size;
	sctx->job.coinbase = (uchar*) realloc( sctx->job.coinbase,
                                          sctx->job.coinbase_size );
	sctx->job.xnonce2 = sctx->job.coinbase + coinb1_size + sctx->xnonce1_size;
	hex2bin( sctx->job.coinbase, coinb1, coinb1_size );
	memcpy( sctx->job.coinbase + coinb1_size,
           sctx->xnonce1, sctx->xnonce1_size );
	if ( !sctx->job.job_id || strcmp( sctx->job.job_id, job_id ) )
		memset(sctx->job.xnonce2, 0, sctx->xnonce2_size);
	hex2bin( sctx->job.xnonce2 + sctx->xnonce2_size, coinb2, coinb2_size );
	free( sctx->job.job_id );
	sctx->job.job_id = strdup( job_id );
	hex2bin( sctx->job.prevhash, prevhash, 32 );
   if ( has_claim ) hex2bin( sctx->job.extra, extradata, 32 );
   if ( has_roots ) hex2bin( sctx->job.extra, extradata, 64 );
   if ( opt_sapling )
      hex2bin( sctx->job.final_sapling_hash, finalsaplinghash, 32 );

   if ( is_veil )
   {
      hex2bin( sctx->job.denom10, denom10, 32 );
      hex2bin( sctx->job.denom100, denom100, 32 );
      hex2bin( sctx->job.denom1000, denom1000, 32 );
      hex2bin( sctx->job.denom10000, denom10000, 32 );
      hex2bin( sctx->job.proofoffullnode, prooffullnode, 32 );
   }

	sctx->block_height = getblocheight( sctx );
	hex2bin( sctx->job.nbits, nbits, 4 );
	hex2bin( sctx->job.ntime, stime, 4 );
	sctx->job.clean = clean;
	sctx->job.diff = sctx->next_diff;

	pthread_mutex_unlock( &sctx->work_lock );

	ret = TRUE;

out:
	return ret;
}

static BOOL  stratum_set_difficulty(struct stratum_ctx *sctx, json_t *params)
{
	double diff;

	diff = json_number_value(json_array_get(params, 0));
	if (diff == 0)
		return FALSE;

	pthread_mutex_lock(&sctx->work_lock);
	sctx->next_diff = diff;
	pthread_mutex_unlock(&sctx->work_lock);
	return TRUE;
}

static BOOL  stratum_reconnect(struct stratum_ctx *sctx, json_t *params)
{
	json_t *port_val;
	char *url;
	const char *host;
	int port;

	host = json_string_value(json_array_get(params, 0));
	port_val = json_array_get(params, 1);
	if (json_is_string(port_val))
		port = atoi(json_string_value(port_val));
	else
		port = (int) json_integer_value(port_val);
	if (!host || !port)
		return FALSE;

	url = (char*) malloc(32 + strlen(host));

	strncpy( url, sctx->url, 15 );
	sprintf( strstr( url, "://" ) + 3, "%s:%d", host, port );

	if (!opt_redirect) {
		applog(LOG_INFO, "Ignoring request to reconnect to %s", url);
		free(url);
		return TRUE;
	}

	applog(LOG_NOTICE, "Server requested reconnection to %s", url);

	free(sctx->url);
	sctx->url = url;
	stratum_disconnect(sctx);

	return TRUE;
}

static BOOL  json_object_set_error(json_t *result, int code, const char *msg)
{
	json_t *val = json_object();
	json_object_set_new(val, "code", json_integer(code));
	json_object_set_new(val, "message", json_string(msg));
	return json_object_set_new(result, "error", val) != -1;
}

/* allow to report algo perf to the pool for algo stats */
static BOOL  stratum_benchdata(json_t *result, json_t *params, int thr_id)
{
	char algo[64] = { 0 };
	char cpuname[80] = { 0 };
	char vendorid[32] = { 0 };
	char compiler[32] = { 0 };
	char arch[16] = { 0 };
	char os[8];
	char *p;
	double cpufreq = 0;
	json_t *val;

	if (!opt_stratum_stats) return FALSE;

	get_currentalgo(algo, sizeof(algo));

#if defined(WIN32) && (defined(_M_X64) || defined(__x86_64__))
	strcpy(os, "win64");
#else
	strcpy(os, is_windows() ? "win32" : "linux");
#endif

//#ifdef _MSC_VER
//	sprintf(compiler, "MSVC %d\n", msver());
//#elif defined(__clang__)
//	sprintf(compiler, "clang %s\n", __clang_version__);
//#elif defined(__GNUC__)
//	sprintf(compiler, "GCC %d.%d.%d\n", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
//#endif

#ifdef __AVX2__
	strcat(compiler, " AVX2");
#elif defined(__AVX__)
	strcat(compiler, " AVX");
#elif defined(__FMA4__)
	strcat(compiler, " FMA4");
#elif defined(__FMA3__)
	strcat(compiler, " FMA3");
#elif defined(__SSE4_2__)
	strcat(compiler, " SSE4.2");
#elif defined(__SSE4_1__)
	strcat(compiler, " SSE4");
#elif defined(__SSE3__)
	strcat(compiler, " SSE3");
#elif defined(__SSE2__)
	strcat(compiler, " SSE2");
#elif defined(__SSE__)
	strcat(compiler, " SSE");
#endif

	cpu_bestfeature(arch, 16);
	if (has_aes_ni()) strcat(arch, " NI");

	cpu_getmodelid(vendorid, 32);
	cpu_getname(cpuname, 80);
	p = strstr(cpuname, " @ ");
	if (p) {
		// linux only
		char freq[32] = { 0 };
		*p = '\0'; p += 3;
		snprintf(freq, 32, "%s", p);
		cpufreq = atof(freq);
		p = strstr(freq, "GHz"); if (p) cpufreq *= 1000;
		applog(LOG_NOTICE, "sharing CPU stats with freq %s", freq);
	}

	compiler[31] = '\0';

	val = json_object();
	json_object_set_new(val, "algo", json_string(algo));
	json_object_set_new(val, "type", json_string("cpu"));
	json_object_set_new(val, "device", json_string(cpuname));
	json_object_set_new(val, "vendorid", json_string(vendorid));
	json_object_set_new(val, "arch", json_string(arch));
	json_object_set_new(val, "freq", json_integer((uint64_t)cpufreq));
	json_object_set_new(val, "memf", json_integer(0));
	json_object_set_new(val, "power", json_integer(0));
	json_object_set_new(val, "khashes", json_real((double)global_hashrate / 1000.0));
	json_object_set_new(val, "intensity", json_real(opt_priority));
	json_object_set_new(val, "throughput", json_integer(opt_n_threads));
	json_object_set_new(val, "client", json_string(PACKAGE_NAME "/" PACKAGE_VERSION));
	json_object_set_new(val, "os", json_string(os));
	json_object_set_new(val, "driver", json_string(compiler));

	json_object_set_new(result, "result", val);

	return TRUE;
}

static BOOL  stratum_get_stats(struct stratum_ctx *sctx, json_t *id, json_t *params)
{
	char *s;
	json_t *val;
	BOOL  ret;

	if (!id || json_is_null(id))
		return FALSE;

	val = json_object();
	json_object_set(val, "id", id);

	ret = stratum_benchdata(val, params, 0);

	if (!ret) {
		json_object_set_error(val, 1, "disabled"); //EPERM
	} else {
		json_object_set_new(val, "error", json_null());
	}

	s = json_dumps(val, 0);
	ret = stratum_send_line(sctx, s);
	json_decref(val);
	free(s);

	return ret;
}

static BOOL  stratum_unknown_method(struct stratum_ctx *sctx, json_t *id)
{
	char *s;
	json_t *val;
	BOOL  ret = FALSE;

	if (!id || json_is_null(id))
		return ret;

	val = json_object();
	json_object_set(val, "id", id);
	json_object_set_new(val, "result", json_false());
	json_object_set_error(val, 38, "unknown method"); // ENOSYS

	s = json_dumps(val, 0);
	ret = stratum_send_line(sctx, s);
	json_decref(val);
	free(s);

	return ret;
}

static BOOL  stratum_pong(struct stratum_ctx *sctx, json_t *id)
{
	char buf[64];
	BOOL  ret = FALSE;

	if (!id || json_is_null(id))
		return ret;

	sprintf(buf, "{\"id\":%d,\"result\":\"pong\",\"error\":null}",
		(int) json_integer_value(id));
	ret = stratum_send_line(sctx, buf);

	return ret;
}

static BOOL  stratum_get_algo(struct stratum_ctx *sctx, json_t *id, json_t *params)
{
	char algo[64] = { 0 };
	char *s;
	json_t *val;
	BOOL  ret = TRUE;

	if (!id || json_is_null(id))
		return FALSE;

	get_currentalgo(algo, sizeof(algo));

	val = json_object();
	json_object_set(val, "id", id);
	json_object_set_new(val, "error", json_null());
	json_object_set_new(val, "result", json_string(algo));

	s = json_dumps(val, 0);
	ret = stratum_send_line(sctx, s);
	json_decref(val);
	free(s);

	return ret;
}


static BOOL  stratum_get_version(struct stratum_ctx *sctx, json_t *id)
{
	char *s;
	json_t *val;
	BOOL  ret;
	
	if (!id || json_is_null(id))
		return FALSE;

	val = json_object();
	json_object_set(val, "id", id);
	json_object_set_new(val, "error", json_null());
	json_object_set_new(val, "result", json_string((const char*)USER_AGENT));
	s = json_dumps(val, 0);
	ret = stratum_send_line(sctx, s);
	json_decref(val);
	free(s);

	return ret;
}

static BOOL  stratum_show_message(struct stratum_ctx *sctx, json_t *id, json_t *params)
{
	char *s;
	json_t *val;
	BOOL  ret;

	val = json_array_get(params, 0);
	if (val)
		applog(LOG_NOTICE, "MESSAGE FROM SERVER: %s", json_string_value(val));
	
	if (!id || json_is_null(id))
		return TRUE;

	val = json_object();
	json_object_set(val, "id", id);
	json_object_set_new(val, "error", json_null());
	json_object_set_new(val, "result", json_true());
	s = json_dumps(val, 0);
	ret = stratum_send_line(sctx, s);
	json_decref(val);
	free(s);

	return ret;
}

BOOL  stratum_handle_method(struct stratum_ctx *sctx, const char *s)
{
	json_t *val, *id, *params;
	json_error_t err;
	const char *method;
	BOOL  ret = FALSE;

	val = JSON_LOADS(s, &err);
	if (!val) {
		applog(LOG_ERR, "JSON decode failed(%d): %s", err.line, err.text);
		goto out;
	}

	method = json_string_value(json_object_get(val, "method"));
	if (!method)
		goto out;

	params = json_object_get(val, "params");

	id = json_object_get(val, "id");

	if (!strcasecmp(method, "mining.notify")) {
		ret = stratum_notify(sctx, params);
      sctx->new_job = TRUE;
      goto out;
	}
	if (!strcasecmp(method, "mining.ping")) { // cgminer 4.7.1+
		if (opt_debug) applog(LOG_DEBUG, "Pool ping");
		ret = stratum_pong(sctx, id);
		goto out;
	}
	if (!strcasecmp(method, "mining.set_difficulty")) {
		ret = stratum_set_difficulty(sctx, params);
		goto out;
	}
	if (!strcasecmp(method, "mining.set_extranonce")) {
		ret = stratum_parse_extranonce(sctx, params, 0);
		goto out;
	}
	if (!strcasecmp(method, "client.reconnect")) {
		ret = stratum_reconnect(sctx, params);
		goto out;
	}
	if (!strcasecmp(method, "client.get_algo")) {
		// will prevent wrong algo parameters on a pool, will be used as test on rejects
		if (!opt_quiet) applog(LOG_NOTICE, "Pool asked your algo parameter");
		ret = stratum_get_algo(sctx, id, params);
		goto out;
	}
	if (!strcasecmp(method, "client.get_stats")) {
		// optional to fill device benchmarks
		ret = stratum_get_stats(sctx, id, params);
		goto out;
	}
	if (!strcasecmp(method, "client.get_version")) {
		ret = stratum_get_version(sctx, id);
		goto out;
	}
	if (!strcasecmp(method, "client.show_message")) {
		ret = stratum_show_message(sctx, id, params);
		goto out;
	}

	if (!ret) {
		// don't fail = disconnect stratum on unknown (and optional?) methods
		if (opt_debug) applog(LOG_WARNING, "unknown stratum method %s!", method);
		ret = stratum_unknown_method(sctx, id);
	}
out:
	if (val)
		json_decref(val);

	return ret;
}

struct thread_q *tq_new(void)
{
	struct thread_q *tq;

	tq = (struct thread_q*) calloc(1, sizeof(*tq));
	if (!tq)
		return NULL;

	INIT_LIST_HEAD(&tq->q);
	pthread_mutex_init(&tq->mutex, NULL);
	pthread_cond_init(&tq->cond, NULL);

	return tq;
}

void tq_free(struct thread_q *tq)
{
	struct tq_ent *ent, *iter;

	if (!tq)
		return;

	list_for_each_entry_safe(ent, iter, &tq->q, q_node, struct tq_ent) {
		list_del(&ent->q_node);
		free(ent);
	}

	pthread_cond_destroy(&tq->cond);
	pthread_mutex_destroy(&tq->mutex);

	memset(tq, 0, sizeof(*tq));	/* poison */
	free(tq);
}

static void tq_freezethaw(struct thread_q *tq, BOOL  frozen)
{
	pthread_mutex_lock(&tq->mutex);

	tq->frozen = frozen;

	pthread_cond_signal(&tq->cond);
	pthread_mutex_unlock(&tq->mutex);
}

void tq_freeze(struct thread_q *tq)
{
	tq_freezethaw(tq, TRUE);
}

void tq_thaw(struct thread_q *tq)
{
	tq_freezethaw(tq, FALSE);
}

BOOL  tq_push(struct thread_q *tq, void *data)
{
	struct tq_ent *ent;
	BOOL  rc = TRUE;

	ent = (struct tq_ent*) calloc(1, sizeof(*ent));
	if (!ent)
		return FALSE;

	ent->data = data;
	INIT_LIST_HEAD(&ent->q_node);

	pthread_mutex_lock(&tq->mutex);

	if (!tq->frozen) {
		list_add_tail(&ent->q_node, &tq->q);
	} else {
		free(ent);
		rc = FALSE;
	}

	pthread_cond_signal(&tq->cond);
	pthread_mutex_unlock(&tq->mutex);

	return rc;
}

void *tq_pop(struct thread_q *tq, const struct timespec *abstime)
{
	struct tq_ent *ent;
	void *rval = NULL;
	int rc;

	pthread_mutex_lock(&tq->mutex);

	if (!list_empty(&tq->q))
		goto pop;

	if (abstime)
		rc = pthread_cond_timedwait(&tq->cond, &tq->mutex, abstime);
	else
		rc = pthread_cond_wait(&tq->cond, &tq->mutex);
	if (rc)
		goto out;
	if (list_empty(&tq->q))
		goto out;

pop:
	ent = list_entry(tq->q.next, struct tq_ent, q_node);
 	rval = ent->data;

	list_del(&ent->q_node);
	free(ent);

out:
	pthread_mutex_unlock(&tq->mutex);
	return rval;
}

/* sprintf can be used in applog */
static char* format_hash(char* buf, uint8_t *hash)
{
	int len = 0;
	for (int i=0; i < 32; i += 4) {
		len += sprintf(buf+len, "%02x%02x%02x%02x ",
			hash[i], hash[i+1], hash[i+2], hash[i+3]);
	}
	return buf;
}

void applog_compare_hash(void *hash, void *hash_ref)
{
        char s[256] = "";
        int len = 0;
        uchar* hash1 = (uchar*)hash;
        uchar* hash2 = (uchar*)hash_ref;
        for (int i=0; i < 32; i += 4) {
                const char *color = memcmp(hash1+i, hash2+i, 4) ? CL_WHT : CL_GRY;
                len += sprintf(s+len, "%s%02x%02x%02x%02x " CL_GRY, color,
                        hash1[i], hash1[i+1], hash1[i+2], hash1[i+3]);
                s[len] = '\0';
        }
        applog(LOG_DEBUG, "%s", s);
}

void applog_hash(void *hash)
{
	char s[128] = {'\0'};
	applog(LOG_DEBUG, "%s", format_hash(s, (uchar*) hash));
}

void applog_hex(void *data, int len)
{
        char* hex = abin2hex((uchar*)data, len);
        applog(LOG_DEBUG, "%s", hex);
        free(hex);
}

void applog_hash64(void *hash)
{
        char s[128] = {'\0'};
        char t[128] = {'\0'};
        applog(LOG_DEBUG, "%s %s", format_hash(s, (uchar*)hash), format_hash(t, &((uchar*)hash)[32]));
}

#define printpfx(n,h) \
	printf("%s%11s%s: %s\n", CL_CYN, n, CL_N, format_hash(s, (uint8_t*) h))

void print_hash_tests(void)
{
	uchar *scratchbuf = NULL;
	char hash[128], s[80];
	char buf[192] = { 0 };
        int algo;
	scratchbuf = (uchar*) calloc(128, 1024);

	printf(CL_WHT "CPU HASH ON EMPTY BUFFER RESULTS:" CL_N "\n\n");

	//buf[0] = 1; buf[64] = 2; // for endian tests
   for ( algo=0; algo < ALGO_COUNT; algo++ )
   {
      exec_hash_function( algo, &hash[0], &buf[0] );
      printpfx( algo_names[algo], hash );
   }

	printf("\n");

	free(scratchbuf);
}

