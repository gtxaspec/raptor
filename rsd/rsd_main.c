/*
 * rsd_main.c -- Raptor RTSP Streaming Daemon entry point
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rsd.h"

/* ── Digest auth credential lookup ── */

typedef struct {
	char username[128];
	char password[128];
} rsd_credentials_t;

static bool rsd_credential_lookup(const char *username, char *password_out, size_t password_max,
				  void *user_data)
{
	const rsd_credentials_t *creds = user_data;
	if (strcmp(username, creds->username) != 0)
		return false;
	rss_strlcpy(password_out, creds->password, password_max);
	return true;
}

/* Static credentials — lives for the process lifetime */
static rsd_credentials_t g_creds;

static Compy_Auth *rsd_auth_new(const char *username, const char *password)
{
	rss_strlcpy(g_creds.username, username, sizeof(g_creds.username));
	rss_strlcpy(g_creds.password, password, sizeof(g_creds.password));
	return Compy_Auth_new("Raptor", rsd_credential_lookup, &g_creds);
}

int main(int argc, char **argv)
{
	/* Seed PRNG for SSRC generation (compy requirement).
	 * Use /dev/urandom — time(NULL) is predictable (RFC 3550 §8.1). */
	{
		unsigned int seed;
		FILE *f = fopen("/dev/urandom", "r");
		if (f && fread(&seed, sizeof(seed), 1, f) == 1)
			srand(seed);
		else
			srand((unsigned)time(NULL) ^ (unsigned)getpid());
		if (f)
			fclose(f);
	}

	rss_daemon_ctx_t dctx;
	int ret = rss_daemon_init(&dctx, "rsd", argc, argv,
				  ""
#ifdef COMPY_HAS_TLS
				  " tls"
#endif
	);
	if (ret != 0)
		return ret < 0 ? 1 : 0;
	if (!rss_config_get_bool(dctx.cfg, "rtsp", "enabled", true)) {
		RSS_INFO("RTSP disabled in config");
		rss_config_free(dctx.cfg);
		rss_daemon_cleanup("rsd");
		return 0;
	}

	rsd_server_t srv = {0};
	srv.cfg = dctx.cfg;
	srv.config_path = dctx.config_path;
	srv.running = dctx.running;
	bool tls_enabled = false;
#ifdef COMPY_HAS_TLS
	tls_enabled = rss_config_get_bool(dctx.cfg, "rtsp", "tls", false);
#endif
	srv.port = rss_config_get_int(dctx.cfg, "rtsp", "port", tls_enabled ? 322 : 554);
	srv.max_clients = rss_config_get_int(dctx.cfg, "rtsp", "max_clients", RSD_MAX_CLIENTS);
	if (srv.max_clients < 1)
		srv.max_clients = 1;
	if (srv.max_clients > RSD_MAX_CLIENTS)
		srv.max_clients = RSD_MAX_CLIENTS;
	srv.session_timeout = rss_config_get_int(dctx.cfg, "rtsp", "session_timeout", 60);
	if (srv.session_timeout < 10)
		srv.session_timeout = 10;
	srv.tcp_sndbuf = rss_config_get_int(dctx.cfg, "rtsp", "tcp_sndbuf", 64 * 1024);
	srv.send_timeout = rss_config_get_int(dctx.cfg, "rtsp", "send_timeout", 10);
	if (srv.send_timeout < 1)
		srv.send_timeout = 1;
	if (srv.send_timeout > 300)
		srv.send_timeout = 300;
	srv.stall_timeout = rss_config_get_int(dctx.cfg, "rtsp", "stall_timeout", 120);
	if (srv.stall_timeout < 0)
		srv.stall_timeout = 0;
	if (srv.stall_timeout > 3600)
		srv.stall_timeout = 3600;
	srv.preauth_timeout = rss_config_get_int(dctx.cfg, "rtsp", "preauth_timeout", 10);
	if (srv.preauth_timeout < 1)
		srv.preauth_timeout = 1;
	if (srv.preauth_timeout > 300)
		srv.preauth_timeout = 300;
	srv.rtcp_sr = rss_config_get_bool(dctx.cfg, "rtsp", "rtcp_sr", true);
	srv.idr_on_join = rss_config_get_bool(dctx.cfg, "rtsp", "idr_on_join", true);
	srv.jpeg_enabled = rss_config_get_bool(dctx.cfg, "rtsp", "jpeg", false);
	srv.sei_timecode = rss_config_get_bool(dctx.cfg, "rtsp", "sei_timecode", true);

	/* backchannel_codecs is consumed per request (so a live change
	 * needs no restart); this pass only validates it once, because a
	 * config that silently offers something else is a debugging
	 * session. */
	{
		const char *bc_list =
			rss_config_get_str(dctx.cfg, "rtsp", "backchannel_codecs", "");
		char bc_unknown[24];
		uint32_t bc_req = rsd_bc_codecs_parse(bc_list, bc_unknown, sizeof(bc_unknown));
		uint32_t bc_eff = rsd_bc_codecs_effective(bc_req);
		char bc_names[48];
		if (bc_unknown[0])
			RSS_WARN("backchannel_codecs: unknown codec \"%s\" ignored (know: "
				 "pcmu,pcma,opus,aac,l16)",
				 bc_unknown);
		if (bc_req & ~rsd_bc_codecs_available())
			RSS_WARN("backchannel_codecs: %s requested but not in this build; "
				 "offering %s",
				 bc_list, rsd_bc_codec_names(bc_eff, bc_names, sizeof(bc_names)));
		else if (bc_list[0] && !bc_req)
			RSS_WARN("backchannel_codecs: \"%s\" names nothing usable; offering %s",
				 bc_list, rsd_bc_codec_names(bc_eff, bc_names, sizeof(bc_names)));
		if (!(bc_eff & RSD_BC_CODEC_PCMU))
			RSS_WARN("backchannel_codecs excludes PCMU, the ONVIF Profile T "
				 "baseline -- conforming ONVIF clients may fail to talk back");
	}
	rsd_endpoints_load(&srv, dctx.cfg);
	rss_strlcpy(srv.session_name,
		    rss_config_get_str(dctx.cfg, "rtsp", "session_name", "Raptor Live"),
		    sizeof(srv.session_name));
	rss_strlcpy(srv.session_info, rss_config_get_str(dctx.cfg, "rtsp", "session_info", ""),
		    sizeof(srv.session_info));
	pthread_mutex_init(&srv.clients_lock, NULL);

	/* Digest auth — enabled when both username and password are set */
	const char *rtsp_user = rss_config_get_str(dctx.cfg, "rtsp", "username", "");
	const char *rtsp_pass = rss_config_get_str(dctx.cfg, "rtsp", "password", "");
	if (rtsp_user[0] && rtsp_pass[0]) {
		srv.auth = rsd_auth_new(rtsp_user, rtsp_pass);
		if (srv.auth)
			RSS_INFO("RTSP Digest auth enabled (realm=Raptor)");
		else
			RSS_WARN("failed to create auth context");
	} else if (rtsp_user[0] || rtsp_pass[0]) {
		RSS_WARN("RTSP auth requires both username and password — auth disabled");
	}

#ifdef COMPY_HAS_TLS
	/* RTSPS — enabled when tls = true in config */
	if (tls_enabled) {
		const char *tls_cert = rss_config_get_str(dctx.cfg, "rtsp", "tls_cert",
							  "/etc/ssl/certs/uhttpd.crt");
		const char *tls_key = rss_config_get_str(dctx.cfg, "rtsp", "tls_key",
							 "/etc/ssl/private/uhttpd.key");
		Compy_TlsConfig tls_cfg = {.cert_path = tls_cert, .key_path = tls_key};
		srv.tls_ctx = Compy_TlsContext_new(tls_cfg);
		if (srv.tls_ctx) {
			/*
			 * Optional ciphersuite preference. Useful on slow SoCs
			 * where the per-record cost of AES-GCM via a kernel
			 * crypto engine outweighs software ChaCha20 — see
			 * Compy_TlsCipherPreference docs in <compy/tls.h>.
			 *
			 * Values: "default" (backend default, typically GCM),
			 *         "chacha20" (force TLS 1.3 CHACHA20-POLY1305).
			 */
			const char *pref = rss_config_get_str(dctx.cfg, "rtsp",
							      "tls_cipher_preference", "default");
			Compy_TlsCipherPreference pref_val = COMPY_TLS_CIPHER_DEFAULT;
			if (strcmp(pref, "chacha20") == 0) {
				pref_val = COMPY_TLS_CIPHER_CHACHA20_ONLY;
			} else if (strcmp(pref, "default") != 0) {
				RSS_WARN("unknown tls_cipher_preference '%s', "
					 "using backend default",
					 pref);
			}
			if (pref_val != COMPY_TLS_CIPHER_DEFAULT) {
				if (Compy_TlsContext_set_cipher_preference(srv.tls_ctx, pref_val) !=
				    0) {
					RSS_WARN("TLS backend does not support "
						 "cipher preference");
				}
			}
			RSS_INFO("RTSPS enabled (cert=%s, port=%d, ciphers=%s)", tls_cert, srv.port,
				 pref);
		} else {
			/* Serving plaintext on a port the operator meant for RTSPS
			 * would expose the Digest handshake and the video. */
			RSS_FATAL("tls = true but cert/key not usable (cert=%s, key=%s); "
				  "refusing to serve RTSP in the clear",
				  tls_cert, tls_key);
			ret = 1;
			goto early_exit;
		}
	}
#endif

	RSS_INFO("RTSP listening on port %d%s", srv.port, tls_enabled ? " (TLS)" : "");
	RSS_DEBUG("  max_clients=%d session_timeout=%d tcp_sndbuf=%d rtcp_sr=%d", srv.max_clients,
		  srv.session_timeout, srv.tcp_sndbuf, srv.rtcp_sr);

	ret = rsd_server_init(&srv);
	if (ret != 0) {
		RSS_FATAL("server init failed");
		goto cleanup;
	}

	rsd_server_run(&srv);

	RSS_INFO("rsd shutting down");

	goto cleanup;

early_exit:
	/* nothing was initialised past the config: no server to deinit */
	if (srv.auth)
		Compy_Auth_free(srv.auth);
	pthread_mutex_destroy(&srv.clients_lock);
	rss_config_free(dctx.cfg);
	rss_daemon_cleanup("rsd");
	return ret;

cleanup:
	/* Clients first: closing a TLS client uses the context it was made with */
	rsd_server_deinit(&srv);
#ifdef COMPY_HAS_TLS
	if (srv.tls_ctx)
		Compy_TlsContext_free(srv.tls_ctx);
#endif
	if (srv.auth)
		Compy_Auth_free(srv.auth);
	pthread_mutex_destroy(&srv.clients_lock);
	rss_config_free(dctx.cfg);

	rss_daemon_cleanup("rsd");

	return 0;
}
