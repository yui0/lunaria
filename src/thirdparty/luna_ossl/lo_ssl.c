/* luna_ossl: the SSL_* slice on Mbed TLS (TLS 1.2 and 1.3).
 *
 * Certificates are checked by luna_ossl's own verifier after the handshake
 * (see lo_verify.c), so the trust store, host / IP checks, purposes and error
 * codes behave as they did under OpenSSL; Mbed TLS only runs the protocol.
 * SPDX-License-Identifier: Apache-2.0 */
#include "lo_x509.h"
#include <errno.h>
#include <pthread.h>
#include <psa/crypto.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_ciphersuites.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <dirent.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <wincrypt.h>
#else
#include <sys/socket.h>
#include <unistd.h>
#endif

/* ---- cipher suites ------------------------------------------------------------ */
struct ssl_cipher_st {
  int id;
  char name[96];
  int kx, auth;
  int tls13;
};
static struct ssl_cipher_st *g_ciphers;
static int g_nciphers;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_psa_ready;

static void tls_init_once(void)
{
  pthread_mutex_lock(&g_lock);
  if (!g_psa_ready) {
    psa_crypto_init();
    const int *list = mbedtls_ssl_list_ciphersuites();
    int n = 0;
    while (list[n]) ++n;
    g_ciphers = calloc((size_t)n + 1, sizeof *g_ciphers);
    for (int i = 0; g_ciphers && i < n; ++i) {
      const mbedtls_ssl_ciphersuite_t *cs = mbedtls_ssl_ciphersuite_from_id(list[i]);
      const char *nm = mbedtls_ssl_get_ciphersuite_name(list[i]);
      if (!cs || !nm) continue;
      struct ssl_cipher_st *c = &g_ciphers[g_nciphers];
      c->id = list[i];
      if (!strncmp(nm, "TLS1-3-", 7)) {
        snprintf(c->name, sizeof c->name, "TLS_%s", nm + 7);
        c->tls13 = 1;
        c->kx = NID_kx_any;
        c->auth = NID_auth_any;
      } else {
        snprintf(c->name, sizeof c->name, "%s", nm);
        c->kx = strstr(nm, "-ECDHE-") ? NID_kx_ecdhe : strstr(nm, "-DHE-") ? NID_kx_dhe : NID_kx_rsa;
        c->auth = strstr(nm, "-ECDSA-") ? NID_auth_ecdsa : NID_auth_rsa;
      }
      for (char *p = c->name; *p; ++p)
        if (*p == '-') *p = '_';
      ++g_nciphers;
    }
    g_psa_ready = 1;
  }
  pthread_mutex_unlock(&g_lock);
}
const char *SSL_CIPHER_get_name(const SSL_CIPHER *c) { return c ? c->name : NULL; }
const char *SSL_CIPHER_standard_name(const SSL_CIPHER *c) { return c ? c->name : NULL; }
int SSL_CIPHER_get_kx_nid(const SSL_CIPHER *c) { return c ? c->kx : NID_undef; }
int SSL_CIPHER_get_auth_nid(const SSL_CIPHER *c) { return c ? c->auth : NID_undef; }
static const SSL_CIPHER *cipher_by_name(const char *n, size_t len)
{
  for (int i = 0; i < g_nciphers; ++i)
    if (strlen(g_ciphers[i].name) == len && !strncasecmp(g_ciphers[i].name, n, len)) return &g_ciphers[i];
  return NULL;
}
static const SSL_CIPHER *cipher_by_id(int id)
{
  for (int i = 0; i < g_nciphers; ++i)
    if (g_ciphers[i].id == id) return &g_ciphers[i];
  return NULL;
}

/* ---- the system CA bundle, parsed once per file version ------------------------------- */
struct bundle {
  char path[1024];
  long long stamp;
  STACK_OF(X509) *certs;
};
static struct bundle g_bundle;
static int load_bundle_file(const char *path, STACK_OF(X509) *out)
{
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  int n = 0;
  X509 *x;
  while ((x = PEM_read_X509(f, NULL, NULL, NULL))) {
    if (luna_sk_push(out, x)) ++n;
    else X509_free(x);
  }
  fclose(f);
  ERR_clear_error();
  return n;
}
static int fill_default_store(X509_STORE *store)
{
  const char *env = getenv(X509_get_default_cert_file_env());
  const char *dir = getenv("SSL_CERT_DIR");
  const char *files[] = { env && *env ? env : X509_get_default_cert_file(), "/etc/ssl/certs/ca-certificates.crt",
                          "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", "/etc/ssl/cert.pem", NULL };
  const char *use = NULL;
  struct stat st = { 0 };
  for (int i = 0; files[i] && !use; ++i)
    if (!stat(files[i], &st) && S_ISREG(st.st_mode)) use = files[i];
  int added = 0;
  pthread_mutex_lock(&g_lock);
  if (use) {
    long long stamp = (long long)st.st_mtime * 1000003LL + (long long)st.st_size;
    if (!g_bundle.certs || strcmp(g_bundle.path, use) || g_bundle.stamp != stamp) {
      sk_X509_pop_free(g_bundle.certs, X509_free);
      g_bundle.certs = luna_sk_new();
      snprintf(g_bundle.path, sizeof g_bundle.path, "%s", use);
      g_bundle.stamp = stamp;
      if (g_bundle.certs) load_bundle_file(use, g_bundle.certs);
    }
    for (int i = 0; g_bundle.certs && i < g_bundle.certs->n; ++i)
      if (X509_STORE_add_cert(store, g_bundle.certs->d[i])) ++added;
  }
#ifdef _WIN32
  else {
    if (!g_bundle.certs || strcmp(g_bundle.path, "wincrypt://ROOT")) {
      static const DWORD locations[] = {
        CERT_SYSTEM_STORE_CURRENT_USER, CERT_SYSTEM_STORE_LOCAL_MACHINE
      };
      STACK_OF(X509) *certs = NULL;
      int opened = 0;
      for (size_t j = 0; j < sizeof locations / sizeof locations[0]; ++j) {
        HCERTSTORE hs = CertOpenStore(CERT_STORE_PROV_SYSTEM_A, 0, 0,
                                      locations[j] | CERT_STORE_READONLY_FLAG, "ROOT");
        if (!hs) continue;
        ++opened;
        if (!certs) certs = luna_sk_new();
        PCCERT_CONTEXT ctx = NULL;
        while (certs && (ctx = CertEnumCertificatesInStore(hs, ctx)) != NULL) {
          const unsigned char *der = ctx->pbCertEncoded;
          X509 *cert = d2i_X509(NULL, &der, (long)ctx->cbCertEncoded);
          if (cert) {
            if (!luna_sk_push(certs, cert)) X509_free(cert);
          }
        }
        CertCloseStore(hs, 0);
      }
      if (opened) {
        sk_X509_pop_free(g_bundle.certs, X509_free);
        g_bundle.certs = certs;
        snprintf(g_bundle.path, sizeof g_bundle.path, "%s", "wincrypt://ROOT");
        g_bundle.stamp = 1;
      } else if (certs) {
        sk_X509_pop_free(certs, X509_free);
      }
      ERR_clear_error();
    }
    for (int i = 0; g_bundle.certs && i < g_bundle.certs->n; ++i)
      if (X509_STORE_add_cert(store, g_bundle.certs->d[i])) ++added;
  }
#endif
  pthread_mutex_unlock(&g_lock);
  if (dir && *dir) {                                              /* a directory of PEM files (hashed names too) */
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
      if (e->d_name[0] == '.') continue;
      char path[2048];
      snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
      STACK_OF(X509) *tmp = luna_sk_new();
      if (tmp && stat(path, &st) == 0 && S_ISREG(st.st_mode) && load_bundle_file(path, tmp))
        for (int i = 0; i < tmp->n; ++i)
          if (X509_STORE_add_cert(store, tmp->d[i])) ++added;
      sk_X509_pop_free(tmp, X509_free);
    }
    if (d) closedir(d);
  }
  return added;
}

/* ---- contexts ------------------------------------------------------------------------- */
struct ssl_method_st { int server; };
static const SSL_METHOD CLIENT_METHOD = { 0 }, SERVER_METHOD = { 1 };
const SSL_METHOD *TLS_client_method(void) { return &CLIENT_METHOD; }
const SSL_METHOD *TLS_server_method(void) { return &SERVER_METHOD; }

struct ssl_ctx_st {
  int refs, server;
  int min_ver, max_ver, verify_mode;
  uint64_t options;
  X509_STORE *store;
  X509 *cert;
  EVP_PKEY *key;
};
SSL_CTX *SSL_CTX_new(const SSL_METHOD *m)
{
  tls_init_once();
  SSL_CTX *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->refs = 1;
  c->server = m ? m->server : 0;
  c->store = X509_STORE_new();
  if (!c->store) {
    free(c);
    return NULL;
  }
  return c;
}
void SSL_CTX_free(SSL_CTX *c)
{
  if (!c || __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
  X509_STORE_free(c->store);
  X509_free(c->cert);
  EVP_PKEY_free(c->key);
  free(c);
}
uint64_t SSL_CTX_set_options(SSL_CTX *c, uint64_t o)
{
  c->options |= o;
  return c->options;
}
void SSL_CTX_set_verify(SSL_CTX *c, int mode, int (*cb)(int, X509_STORE_CTX *))
{
  (void)cb;
  c->verify_mode = mode;
}
int SSL_CTX_set_default_verify_paths(SSL_CTX *c) { return fill_default_store(c->store) > 0; }
int SSL_CTX_set_min_proto_version(SSL_CTX *c, int v)
{
  c->min_ver = v;
  return 1;
}
int SSL_CTX_set_max_proto_version(SSL_CTX *c, int v)
{
  c->max_ver = v;
  return 1;
}
int SSL_CTX_use_certificate(SSL_CTX *c, X509 *x)
{
  if (!x || !X509_up_ref(x)) return 0;
  X509_free(c->cert);
  c->cert = x;
  return 1;
}
int SSL_CTX_use_PrivateKey(SSL_CTX *c, EVP_PKEY *k)
{
  if (!k || !EVP_PKEY_up_ref(k)) return 0;
  EVP_PKEY_free(c->key);
  c->key = k;
  return 1;
}
X509_STORE *SSL_CTX_get_cert_store(const SSL_CTX *c) { return c->store; }

/* ---- connections ------------------------------------------------------------------------- */
struct ssl_st {
  SSL_CTX *ctx;
  int role;                                   /* 0 = from the method, 1 client, 2 server */
  int fd;
  BIO *rbio, *wbio;
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_x509_crt own_crt;
  mbedtls_pk_context own_key;
  int ready, hs_done, failed;
  int last;                                   /* the Mbed TLS code of the last operation */
  int shutdown_flags;
  long mode;
  char *sni;
  X509_VERIFY_PARAM param;
  long verify_result;
  int suites12[64], n12, suites13[16], n13;
  int have12, have13;
  int suites[96];
  char *alpn_buf;
  const char *alpn_names[17];
  STACK_OF(SSL_CIPHER) *cipher_view;
  STACK_OF(X509) *peer_chain;
};
SSL *SSL_new(SSL_CTX *c)
{
  SSL *s = calloc(1, sizeof *s);
  if (!s) return NULL;
  __atomic_add_fetch(&c->refs, 1, __ATOMIC_RELAXED);
  s->ctx = c;
  s->fd = -1;
  s->verify_result = X509_V_OK;
  mbedtls_ssl_init(&s->ssl);
  mbedtls_ssl_config_init(&s->conf);
  mbedtls_x509_crt_init(&s->own_crt);
  mbedtls_pk_init(&s->own_key);
  return s;
}
void SSL_free(SSL *s)
{
  if (!s) return;
  mbedtls_ssl_free(&s->ssl);
  mbedtls_ssl_config_free(&s->conf);
  mbedtls_x509_crt_free(&s->own_crt);
  mbedtls_pk_free(&s->own_key);
  BIO_free(s->rbio);
  BIO_free(s->wbio);
  free(s->sni);
  free(s->alpn_buf);
  lo_param_clear(&s->param);
  luna_sk_free(s->cipher_view);
  sk_X509_pop_free(s->peer_chain, X509_free);
  SSL_CTX_free(s->ctx);
  free(s);
}
int SSL_set_fd(SSL *s, int fd)
{
  s->fd = fd;
  return 1;
}
void SSL_set_bio(SSL *s, BIO *r, BIO *w)
{
  s->rbio = r;
  s->wbio = w;
}
void SSL_set_connect_state(SSL *s) { s->role = 1; }
void SSL_set_accept_state(SSL *s) { s->role = 2; }
long SSL_set_mode(SSL *s, long m)
{
  s->mode |= m;
  return s->mode;
}
long SSL_set_tlsext_host_name_fn(SSL *s, const char *name)
{
  char *d = name ? strdup(name) : NULL;
  if (name && !d) return 0;
  free(s->sni);
  s->sni = d;
  return 1;
}
int SSL_set1_host(SSL *s, const char *name) { return X509_VERIFY_PARAM_set1_host(&s->param, name, 0); }
X509_VERIFY_PARAM *SSL_get0_param(SSL *s) { return &s->param; }
long SSL_get_verify_result(const SSL *s) { return s->verify_result; }
int SSL_is_init_finished(const SSL *s) { return s->hs_done; }
int SSL_get_shutdown(const SSL *s) { return s->shutdown_flags; }
int SSL_pending(const SSL *s)
{
  return s->ready && s->hs_done ? (int)mbedtls_ssl_get_bytes_avail((mbedtls_ssl_context *)&s->ssl) : 0;
}
const char *SSL_get_version(const SSL *s)
{
  return s->ready && s->hs_done ? mbedtls_ssl_get_version((mbedtls_ssl_context *)&s->ssl) : "unknown";
}
const SSL_CIPHER *SSL_get_current_cipher(const SSL *s)
{
  if (!s->ready || !s->hs_done) return NULL;
  return cipher_by_id(mbedtls_ssl_get_ciphersuite_id_from_ssl(&s->ssl));
}
static STACK_OF(SSL_CIPHER) *all_ciphers(void)
{
  STACK_OF(SSL_CIPHER) *sk = luna_sk_new();
  for (int i = 0; sk && i < g_nciphers; ++i) luna_sk_push(sk, &g_ciphers[i]);
  return sk;
}
STACK_OF(SSL_CIPHER) *SSL_get1_supported_ciphers(SSL *s)
{
  (void)s;
  return all_ciphers();
}
STACK_OF(SSL_CIPHER) *SSL_get_ciphers(const SSL *cs)
{
  SSL *s = (SSL *)cs;
  if (!s->cipher_view) s->cipher_view = all_ciphers();
  return s->cipher_view;
}
static int parse_list(const char *list, int tls13, int *out, int cap)
{
  int n = 0;
  while (*list) {
    const char *end = strchr(list, ':');
    size_t len = end ? (size_t)(end - list) : strlen(list);
    const SSL_CIPHER *c = len ? cipher_by_name(list, len) : NULL;
    if (c && c->tls13 == tls13 && n < cap) out[n++] = c->id;
    list += len + (end ? 1 : 0);
  }
  return n;
}
int SSL_set_cipher_list(SSL *s, const char *l)
{
  s->n12 = parse_list(l, 0, s->suites12, 64);
  s->have12 = 1;
  return s->n12 > 0;
}
int SSL_set_ciphersuites(SSL *s, const char *l)
{
  s->n13 = parse_list(l, 1, s->suites13, 16);
  s->have13 = 1;
  return s->n13 > 0;
}
int SSL_set_alpn_protos(SSL *s, const unsigned char *p, unsigned len)
{
  char *buf = malloc((size_t)len + 17);
  if (!buf) return 1;
  int n = 0;
  size_t o = 0;
  for (unsigned i = 0; i < len && n < 16;) {
    unsigned k = p[i];
    if (!k || i + 1 + k > len) {
      free(buf);
      return 1;
    }
    memcpy(buf + o, p + i + 1, k);
    buf[o + k] = 0;
    s->alpn_names[n++] = buf + o;
    o += k + 1;
    i += 1 + k;
  }
  s->alpn_names[n] = NULL;
  free(s->alpn_buf);
  s->alpn_buf = buf;
  return 0;                                                       /* OpenSSL: 0 means success here */
}
void SSL_get0_alpn_selected(const SSL *s, const unsigned char **data, unsigned *len)
{
  const char *p = s->ready && s->hs_done ? mbedtls_ssl_get_alpn_protocol(&s->ssl) : NULL;
  *data = (const unsigned char *)p;
  *len = p ? (unsigned)strlen(p) : 0;
}
const char *SSL_get_servername(const SSL *s, int type) { return type == 0 ? s->sni : NULL; }
long SSL_CTX_set_session_cache_mode(SSL_CTX *c, long mode)
{
  (void)c;
  return mode;
}
void SSL_CTX_sess_set_new_cb(SSL_CTX *c, int (*cb)(SSL *, SSL_SESSION *))
{
  (void)c;
  (void)cb;
}
void SSL_SESSION_free(SSL_SESSION *s) { (void)s; }
int SSL_SESSION_up_ref(SSL_SESSION *s)
{
  (void)s;
  return 1;
}
int SSL_set_session(SSL *s, SSL_SESSION *sess)
{
  (void)s;
  (void)sess;
  return 1;
}
SSL_SESSION *SSL_get_session(const SSL *s) { return (SSL_SESSION *)s; }
const unsigned char *SSL_SESSION_get_id(const SSL_SESSION *ss, unsigned *len)
{
  const SSL *s = (const SSL *)ss;
  const mbedtls_ssl_session *sess = s->ready && s->hs_done ? s->ssl.MBEDTLS_PRIVATE(session) : NULL;
  if (len) *len = sess ? (unsigned)sess->MBEDTLS_PRIVATE(id_len) : 0;
  return sess ? sess->MBEDTLS_PRIVATE(id) : NULL;
}

/* ---- transport callbacks ----------------------------------------------------------------- */
static int io_would_block(void)
{
#ifdef _WIN32
  int e = WSAGetLastError();
  return e == WSAEWOULDBLOCK || e == WSAEINTR || e == WSAETIMEDOUT;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}
static int cb_send(void *ctx, const unsigned char *buf, size_t len)
{
  SSL *s = ctx;
  if (s->wbio) {
    int n = BIO_write(s->wbio, buf, (int)(len > 0x7fffffff ? 0x7fffffff : len));
    return n > 0 ? n : MBEDTLS_ERR_SSL_WANT_WRITE;
  }
  if (s->fd < 0) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
#ifdef MSG_NOSIGNAL
  int flags = MSG_NOSIGNAL;
#else
  int flags = 0;
#endif
  long n = (long)send(s->fd, (const char *)buf, len, flags);
  if (n >= 0) return (int)n;
  return io_would_block() ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_CONN_EOF;
}
static int cb_recv(void *ctx, unsigned char *buf, size_t len)
{
  SSL *s = ctx;
  if (s->rbio) {
    int n = BIO_read(s->rbio, buf, (int)(len > 0x7fffffff ? 0x7fffffff : len));
    if (n > 0) return n;
    return n == 0 ? 0 : MBEDTLS_ERR_SSL_WANT_READ;
  }
  if (s->fd < 0) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
  long n = (long)recv(s->fd, (char *)buf, len, 0);
  if (n >= 0) return (int)n;
  return io_would_block() ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_CONN_EOF;
}

/* ---- handshake ------------------------------------------------------------------------------- */
static int prepare(SSL *s)
{
  if (s->ready) return 0;
  int server = s->role ? s->role == 2 : s->ctx->server;
  int rc = mbedtls_ssl_config_defaults(&s->conf, server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
                                       MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (rc) return rc;
  mbedtls_ssl_conf_rng(&s->conf, luna_ossl_rng, NULL);
  mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_NONE);        /* verified by lo_verify.c afterwards */
  int lo = s->ctx->min_ver, hi = s->ctx->max_ver;
  mbedtls_ssl_protocol_version vmin = lo >= TLS1_3_VERSION ? MBEDTLS_SSL_VERSION_TLS1_3 : MBEDTLS_SSL_VERSION_TLS1_2;
  mbedtls_ssl_protocol_version vmax = hi && hi < TLS1_3_VERSION ? MBEDTLS_SSL_VERSION_TLS1_2 : MBEDTLS_SSL_VERSION_TLS1_3;
  if (hi && hi < TLS1_2_VERSION) return MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION;
  mbedtls_ssl_conf_min_tls_version(&s->conf, vmin);
  mbedtls_ssl_conf_max_tls_version(&s->conf, vmax);
  if (s->have12 || s->have13) {
    int n = 0;
    for (int i = 0; i < g_nciphers; ++i) {
      const SSL_CIPHER *c = &g_ciphers[i];
      int chosen = 1;
      if (!c->tls13 && s->have12) {
        chosen = 0;
        for (int k = 0; k < s->n12; ++k) chosen |= s->suites12[k] == c->id;
      } else if (c->tls13 && s->have13) {
        chosen = 0;
        for (int k = 0; k < s->n13; ++k) chosen |= s->suites13[k] == c->id;
      }
      if (chosen && n < 94) s->suites[n++] = c->id;
    }
    s->suites[n] = 0;
    mbedtls_ssl_conf_ciphersuites(&s->conf, s->suites);
  }
  if (s->alpn_buf) {
    rc = mbedtls_ssl_conf_alpn_protocols(&s->conf, s->alpn_names);
    if (rc) return rc;
  }
  if (server) {
    const unsigned char *cder;
    size_t clen;
    unsigned char *kder = NULL;
    if (!s->ctx->cert || !s->ctx->key || !luna_x509_der(s->ctx->cert, &cder, &clen)) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    rc = mbedtls_x509_crt_parse_der(&s->own_crt, cder, clen);
    if (rc) return rc;
    PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(s->ctx->key);
    int klen = p8 ? i2d_PKCS8_PRIV_KEY_INFO(p8, &kder) : 0;
    PKCS8_PRIV_KEY_INFO_free(p8);
    if (klen <= 0) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    rc = mbedtls_pk_parse_key(&s->own_key, kder, (size_t)klen, NULL, 0, luna_ossl_rng, NULL);
    OPENSSL_clear_free(kder, (size_t)klen);
    if (rc) return rc;
    rc = mbedtls_ssl_conf_own_cert(&s->conf, &s->own_crt, &s->own_key);
    if (rc) return rc;
  }
  rc = mbedtls_ssl_setup(&s->ssl, &s->conf);
  if (rc) return rc;
  if (s->sni && !server) {
    rc = mbedtls_ssl_set_hostname(&s->ssl, s->sni);
    if (rc) return rc;
  }
  mbedtls_ssl_set_bio(&s->ssl, s, cb_send, cb_recv, NULL);
  s->ready = 1;
  return 0;
}
static STACK_OF(X509) *peer_certs(SSL *s)
{
  if (s->peer_chain) return s->peer_chain;
  const mbedtls_x509_crt *c = s->ready ? mbedtls_ssl_get_peer_cert(&s->ssl) : NULL;
  STACK_OF(X509) *sk = luna_sk_new();
  for (; sk && c; c = c->next) {
    X509 *x = luna_x509_from_der(c->raw.p, c->raw.len);
    if (x && !luna_sk_push(sk, x)) X509_free(x);
    if (!x && c == mbedtls_ssl_get_peer_cert(&s->ssl)) {                /* an unreadable leaf is no chain at all */
      sk_X509_pop_free(sk, X509_free);
      sk = luna_sk_new();
      break;
    }
  }
  s->peer_chain = sk;
  return sk;
}
STACK_OF(X509) *SSL_get_peer_cert_chain(const SSL *s) { return peer_certs((SSL *)s); }
X509 *SSL_get1_peer_certificate(const SSL *s)
{
  STACK_OF(X509) *c = peer_certs((SSL *)s);
  X509 *x = c && c->n ? c->d[0] : NULL;
  if (x) X509_up_ref(x);
  return x;
}
static int verify_peer(SSL *s)
{
  STACK_OF(X509) *chain = peer_certs(s);
  if (!chain || !chain->n) {
    s->verify_result = X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT;
    return 0;
  }
  STACK_OF(X509) *untrusted = luna_sk_new();
  for (int i = 1; untrusted && i < chain->n; ++i) luna_sk_push(untrusted, chain->d[i]);
  X509_STORE_CTX *vc = X509_STORE_CTX_new();
  int ok = 0;
  if (vc && untrusted && X509_STORE_CTX_init(vc, s->ctx->store, chain->d[0], untrusted)) {
    lo_param_copy(&vc->param, &s->param);
    vc->param.purpose = X509_PURPOSE_SSL_SERVER;
    vc->param.auth_level = 1;
    ok = X509_verify_cert(vc) == 1;
    s->verify_result = X509_STORE_CTX_get_error(vc);
  }
  X509_STORE_CTX_free(vc);
  luna_sk_free(untrusted);
  return ok;
}
static int handshake(SSL *s)
{
  if (s->hs_done) return 1;
  if (s->failed) return -1;
  int rc = prepare(s);
  if (!rc) {
    do rc = mbedtls_ssl_handshake(&s->ssl);
    while (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET);
  }
  s->last = rc;
  if (rc) {
    if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE && rc != MBEDTLS_ERR_SSL_CONN_EOF) {
      luna_ossl_err_mbed(ERR_LIB_SSL, rc);
      s->failed = 1;
    }
    return -1;
  }
  int server = s->role ? s->role == 2 : s->ctx->server;
  if (!server && s->ctx->verify_mode & SSL_VERIFY_PEER && !verify_peer(s)) {
    mbedtls_ssl_send_alert_message(&s->ssl, MBEDTLS_SSL_ALERT_LEVEL_FATAL, MBEDTLS_SSL_ALERT_MSG_BAD_CERT);
    luna_ossl_err(ERR_LIB_SSL, LO_R_CERT_VERIFY_FAILED);
    s->last = LO_R_CERT_VERIFY_FAILED;
    s->failed = 1;
    return -1;
  }
  s->hs_done = 1;
  return 1;
}
int SSL_do_handshake(SSL *s) { return handshake(s); }
int SSL_connect(SSL *s)
{
  if (!s->role) s->role = 1;
  return handshake(s);
}
int SSL_accept(SSL *s)
{
  if (!s->role) s->role = 2;
  return handshake(s);
}
int SSL_read(SSL *s, void *buf, int n)
{
  if (!s->hs_done) {
    int r = handshake(s);
    if (r <= 0) return r;
  }
  if (n <= 0) return 0;
  int rc;
  do rc = mbedtls_ssl_read(&s->ssl, buf, (size_t)n);
  while (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET);
  if (rc > 0) return rc;
  if (rc == 0) rc = MBEDTLS_ERR_SSL_CONN_EOF;
  s->last = rc;
  if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
    s->shutdown_flags |= SSL_RECEIVED_SHUTDOWN;
    return 0;
  }
  if (rc == MBEDTLS_ERR_SSL_CONN_EOF) {
    errno = 0;
    return 0;
  }
  if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) luna_ossl_err_mbed(ERR_LIB_SSL, rc);
  return -1;
}
int SSL_write(SSL *s, const void *buf, int n)
{
  if (!s->hs_done) {
    int r = handshake(s);
    if (r <= 0) return r;
  }
  if (n <= 0) return 0;
  int rc = mbedtls_ssl_write(&s->ssl, buf, (size_t)n);
  if (rc > 0) return rc;
  s->last = rc;
  if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE && rc != MBEDTLS_ERR_SSL_CONN_EOF)
    luna_ossl_err_mbed(ERR_LIB_SSL, rc);
  return rc == 0 ? 0 : -1;
}
int SSL_shutdown(SSL *s)
{
  if (!s->ready || !s->hs_done) return 0;
  if (!(s->shutdown_flags & SSL_SENT_SHUTDOWN)) {
    int rc = mbedtls_ssl_close_notify(&s->ssl);
    if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
      s->last = rc;
      return -1;
    }
    s->shutdown_flags |= SSL_SENT_SHUTDOWN;
  }
  return (s->shutdown_flags & SSL_RECEIVED_SHUTDOWN) ? 1 : 0;
}
int SSL_get_error(const SSL *s, int ret)
{
  if (ret > 0) return SSL_ERROR_NONE;
  switch (s->last) {
  case 0: return ret == 0 ? SSL_ERROR_ZERO_RETURN : SSL_ERROR_SYSCALL;
  case MBEDTLS_ERR_SSL_WANT_READ: return SSL_ERROR_WANT_READ;
  case MBEDTLS_ERR_SSL_WANT_WRITE: return SSL_ERROR_WANT_WRITE;
  case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY: return SSL_ERROR_ZERO_RETURN;
  case MBEDTLS_ERR_SSL_CONN_EOF: return SSL_ERROR_SYSCALL;
  default: return SSL_ERROR_SSL;
  }
}
