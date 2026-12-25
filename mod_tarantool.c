/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 2.0 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either expressed or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * mod_tarantool.c -- Tarantool Core DB driver module
 *
 * Implements the switch_database_interface so that FreeSWITCH's Core DB
 * (channels/calls/registrations and everything routed through
 * switch_core_db_*) can run on Tarantool's SQL over the IPROTO binary
 * protocol, without ODBC/libtarantool.
 *
 * Features (v1):
 *   - profiles: independent connection pools keyed by DSN (tarantool://<name>)
 *   - unix-socket / TCP, chap-sha1 auth, bounded timeouts
 *   - multi-host failover with exponential backoff; SELECT-only retry
 *   - declarative DDL translation (primaryKey / primaryKeyAdd / addField)
 *   - batch statement execution for sofia-style "stmt1;stmt2" SQL strings
 *   - API: tarantool status|list|stats|ping|sql|translate|debug|sqlstats|cache|prepare|reload|drop|version|help
 */

#include <switch.h>

#include <errno.h>
#include <inttypes.h>
#include <time.h>              /* clock_gettime / struct timespec */
#include <unistd.h>            /* getentropy() */

/* Local copy for FreeSWITCH 1.10 compatibility (uuidv7_pvt.h added in 1.11).
 * The header is self-contained (stddef/stdint only, static inline) and
 * carries the original Apache-2.0 license from LiosK/uuidv7-h. */
#include "switch_uuidv7_pvt.h"

#include "tnt_client.h"
#include "tnt_rules.h"
#include "tnt_sql.h"
#include "tnt_stats.h"
#include "tnt_tcache.h"

switch_loadable_module_interface_t *MODULE_INTERFACE;

SWITCH_MODULE_LOAD_FUNCTION(mod_tarantool_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_tarantool_shutdown);
SWITCH_MODULE_DEFINITION(mod_tarantool, mod_tarantool_load, mod_tarantool_shutdown, NULL);

/* Maximum number of <profile> entries in tarantool.conf.xml.
 * Bounds glob->profiles[] in tnt_global_t (~3 KB per profile). The array
 * lives on the heap: config_load() parses into a malloc'ed snapshot and
 * swaps it into glob under the mutex, so no large struct is ever placed
 * on the stack. Extra profiles are skipped with a warning, never fatal. */
#define TNT_PROFILES_MAX	32
#define TNT_BATCH_INIT		4096
/* Cap for the diagnostic handle registry (tarantool conns). This is NOT
 * a connection limit — real connections are bounded by the FreeSWITCH
 * switch_cache_db pool. Only affects tracking visibility in 'conns'. */
#define TNT_HANDLES_MAX		256
/* Maximum number of <tls><profile> entries in tarantool.conf.xml.
 * TLS client profiles are a v1.1 placeholder (server-side TLS is
 * Enterprise-only on Tarantool CE); parsed and stored for forward
 * compatibility. Exceeding the cap is logged, never fatal. */
#define TNT_PROFILES_TLS_MAX	16

/* <maintenance>: periodic cleanup SQL. One shared interval for all entries,
 * each entry carries its own profile. Bodies are rejected (never truncated)
 * when larger than TNT_MAINT_SQL_LEN; more than TNT_MAINT_MAX entries are
 * ignored with a warning. */
#define TNT_MAINT_MAX		16
#define TNT_MAINT_SQL_LEN	4096
#define TNT_MAINT_MIN_INTERVAL	60
#define TNT_MAINT_MAX_INTERVAL	3600

/* Module version, reported by the 'tarantool version' API command.
 * Bump on every feature release (X.Y.Z). */
#define TNT_VERSION	"1.0.21"

typedef struct tnt_maint_sql {
	char profile[64];			/* <sql profile="..."> */
	char sql[TNT_MAINT_SQL_LEN];	/* one or more ';'-separated statements */
} tnt_maint_sql_t;

/* Per-handle connection context. Each handle owns a small pool of
 * independent sessions (tnt_session_t: one TCP/unix connection plus its
 * own failover state and prepared-statement cache); statements are
 * distributed round-robin. pool-size=1 (the default) reproduces the
 * classic one-connection-per-handle behaviour. */
typedef struct tnt_handle {
	char profile_name[64];
	tnt_profile_cfg_t profile;	/* deep copy at handle_new time */
	tnt_rules_t *rules;			/* immutable rules snapshot (atomically
								 * swapped on reload; retired via the
								 * glob grace list once in-flight readers
								 * are done) */
	uint32_t rules_epoch;		/* glob->rules_epoch snapshot; a mismatch
								 * triggers the lazy rules refresh */
	switch_mutex_t *lock;		/* short critical sections only: session
								 * pick (round-robin cursor), transaction
								 * pinning, first-callsite recording, CLI
								 * access to the pool. NOT held across SQL
								 * execution - that is the per-conn lock */
	tnt_session_t sessions[TNT_POOL_MAX];	/* the connection pool */
	int pool_size;				/* effective size (1..TNT_POOL_MAX) */
	int rr;						/* round-robin cursor (under h->lock) */
	int tx_pinned;				/* 1 = a transaction is in progress: all
								 * statements go to sessions[tx_idx] */
	int tx_idx;					/* pinned session index (under h->lock) */
	switch_mutex_t *conn_locks[TNT_POOL_MAX];	/* per-connection mutex:
								 * serializes statements on ONE conn, so
								 * pool_size>1 runs statements in parallel */
	switch_bool_t auto_commit;
	int affected_rows;
	uint64_t n_queries;			/* total statements sent through this handle */
	int64_t created_mono;		/* CLOCK_MONOTONIC ms at handle_new */
	int caller_set;				/* first callsite that used this handle */
	char caller_file[64];
	char caller_func[64];
	int caller_line;
} tnt_handle_t;

/* One <tls><profile> entry (v1.1 placeholder; see TNT_PROFILES_TLS_MAX). */
typedef struct tnt_tls_profile {
	char name[64];
	char ca_file[256];
	char cert_file[256];
	char key_file[256];
	int verify;					/* 1 = verify the server certificate */
	int verify_host;			/* 1 = also verify the hostname */
	char min_version[16];		/* e.g. "TLSv1.2" */
} tnt_tls_profile_t;

/* Retired immutable rules snapshot: it may still be read by in-flight
 * statements (the exec path reads h->rules without any lock), so it is
 * freed only after a grace period. Reloads are rare (manual), so the
 * list is almost always empty. */
#define TNT_RULES_RETIRED_MAX	16
#define TNT_RULES_RETIRE_MS		60000

typedef struct tnt_rules_retired {
	tnt_rules_t *rules;
	int64_t retired_mono;		/* CLOCK_MONOTONIC ms */
} tnt_rules_retired_t;

/* ------------------------------------------------------------------ */
/* global configuration snapshot                                       */
/* ------------------------------------------------------------------ */

typedef struct tnt_global {
	switch_mutex_t *mutex;
	switch_memory_pool_t *pool;	/* module pool (load-time), used for handle locks */
	tnt_profile_cfg_t profiles[TNT_PROFILES_MAX];
	int nprofiles;
	tnt_tls_profile_t tls_profiles[TNT_PROFILES_TLS_MAX];
	int ntls_profiles;
	tnt_rules_t rules;
	tnt_maint_sql_t maint_sql[TNT_MAINT_MAX];
	int nmaint_sql;
	int maint_interval;			/* seconds; 0 = disabled */
	int maint_enabled;			/* effective: enable attr AND >=1 valid <sql> */
	int64_t maint_last_run_mono;	/* CLOCK_MONOTONIC ms of the last round */
	uint64_t maint_runs;			/* completed rounds */
	uint32_t default_action_add;
	char uuid_default_32[64];
	char uuid_default_210[64];
	uint32_t ping_idle_ms;
	uint32_t ping_timeout_ms;
	uint32_t reconnect_ms;
	int debug;					/* tarantool debug on/off */
	char debug_profile[64];		/* optional per-profile filter */
	tnt_handle_t *handles[TNT_HANDLES_MAX];
	int nhandles;
	tnt_stats_t stats;			/* "tarantool sqlstats" runtime counters */
	switch_mutex_t *stats_mutex;/* serializes stats mutation vs accounting */
	uint32_t rules_epoch;		/* bumped on every rules swap; handles
								 * refresh lazily on their next SQL call */
	/* statement translate cache ("tarantool cache ..."): dynamic,
	 * self-populating, keyed by the raw statement text hash; invalidated
	 * wholesale on every rules swap */
	int cache_cfg;				/* <param name="cache"/> (config value) */
	tnt_tcache_t tcache;
	switch_mutex_t *cache_mutex;/* serializes cache mutation vs lookup */
	/* prepared statements ("tarantool prepare ...", stage 2): the per-conn
	 * stmt_id cache lives in tnt_conn_t; these are the module-wide
	 * counters (all mutated under cache_mutex) */
	uint64_t p_prepares;		/* IPROTO_PREPARE requests sent */
	uint64_t p_execs;			/* statements executed via a prepared stmt */
	uint64_t p_phits;			/* per-conn prep-cache hits */
	uint64_t p_fallbacks;		/* prepared -> plain-path fallbacks */
	uint64_t p_errors;			/* PREPARE refused by the server */
	/* retired immutable rules snapshots (all mutations under glob->mutex) */
	tnt_rules_retired_t rules_retired[TNT_RULES_RETIRED_MAX];
	int nrules_retired;
	/* shared circuit breaker (<settings> cb-mode / cb-failure-threshold /
	 * cb-timeout). The per-host breaker registry itself lives in
	 * tnt_client.c; these values are pushed into it by config_load(). */
	int cb_mode;				/* cb_mode_t */
	int cb_failure_threshold;
	int64_t cb_timeout_ms;
} tnt_global_t;

static tnt_global_t *glob = NULL;

/* Set by a successful reload so the <maintenance> thread re-reads the config
 * immediately (enable/interval/<sql> hot-applied, latency <= 250 ms). */
static int maint_wakeup = 0;
/* forward decls: the <maintenance> thread is defined below api_tarantool but
 * referenced by the "tarantool maintenance restart" subcommand */
static switch_thread_t *maint_thread;
static int maint_thread_running;
static void *SWITCH_THREAD_FUNC tnt_maint_run(switch_thread_t *thread, void *obj);

/* Set while parsing when a <views> body exceeds TNT_VIEW_BODY_LEN. Such a
 * configuration must be REJECTED as a whole: on load the module refuses to
 * start (SWITCH_STATUS_TERM), on reload the previously applied config stays. */
static int tnt_cfg_view_fatal = 0;

/* ------------------------------------------------------------------ */
/* config parsing                                                      */
/* ------------------------------------------------------------------ */

static int parse_bool_attr(const char *v, int def)
{
	if (!v)
		return def;
	if (!strcasecmp(v, "true") || !strcasecmp(v, "yes") || !strcmp(v, "1"))
		return 1;
	if (!strcasecmp(v, "false") || !strcasecmp(v, "no") || !strcmp(v, "0"))
		return 0;
	return def;
}

static uint32_t parse_ms(const char *v, uint32_t def)
{
	if (!v)
		return def;
	return (uint32_t)atol(v);
}

/* Parse the skip-index-except CSV ("sd_uuid, sd_sip_from_host, ...") into
 * p->index_except. Names are trimmed, compared case-insensitively, and
 * deduplicated; over-long names and entries past TNT_INDEX_EXCEPT_MAX are
 * dropped with a WARNING (never silently truncated). */
static void parse_index_except(tnt_profile_cfg_t *p, const char *csv)
{
	const char *s = csv;

	while (s && *s) {
		const char *e;
		size_t n;
		char nm[TNT_INDEX_NAME_LEN];
		int i, dup = 0;

		while (*s == ',' || isspace((unsigned char)*s))
			s++;
		if (!*s)
			break;
		e = s;
		while (*e && *e != ',')
			e++;
		n = (size_t)(e - s);
		while (n > 0 && isspace((unsigned char)s[n - 1]))
			n--;
		if (n == 0) {
			s = *e ? e + 1 : e;
			continue;
		}
		if (n >= sizeof(nm)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: profile '%s': skip-index-except entry longer "
							  "than %d chars ignored\n",
							  p->name[0] ? p->name : "(unnamed)", TNT_INDEX_NAME_LEN - 1);
			s = *e ? e + 1 : e;
			continue;
		}
		memcpy(nm, s, n);
		nm[n] = '\0';
		for (i = 0; i < p->nindex_except; i++) {
			if (!strcasecmp(p->index_except[i], nm)) {
				dup = 1;
				break;
			}
		}
		if (dup) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: profile '%s': duplicate skip-index-except "
							  "entry '%s' ignored\n",
							  p->name[0] ? p->name : "(unnamed)", nm);
		} else if (p->nindex_except >= TNT_INDEX_EXCEPT_MAX) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: profile '%s': skip-index-except limit %d reached, "
							  "remaining entries ignored\n",
							  p->name[0] ? p->name : "(unnamed)", TNT_INDEX_EXCEPT_MAX);
			break;
		} else {
			snprintf(p->index_except[p->nindex_except], TNT_INDEX_NAME_LEN, "%s", nm);
			p->nindex_except++;
		}
		s = *e ? e + 1 : e;
	}
	if (p->nindex_except == 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: profile '%s': skip-index-except has no valid names\n",
						  p->name[0] ? p->name : "(unnamed)");
	}
}

/* 1 when the index name is listed in skip-index-except (case-insensitive). */
static int profile_index_allowed(const tnt_profile_cfg_t *p, const char *name)
{
	int i;

	for (i = 0; i < p->nindex_except; i++) {
		if (!strcasecmp(p->index_except[i], name))
			return 1;
	}
	return 0;
}

/* parse a host block (either inline profile params or a <host> child) */
static void parse_host_params(switch_xml_t xml, tnt_host_cfg_t *h,
							  uint32_t *query_timeout, char *user, size_t user_len,
							  char *pass, size_t pass_len)
{
	switch_xml_t p;

	for (p = switch_xml_child(xml, "param"); p; p = p->next) {
		const char *name = switch_xml_attr(p, "name");
		const char *value = switch_xml_attr(p, "value");

		if (!name || !value)
			continue;
		if (!strcasecmp(name, "unix-socket")) {
			snprintf(h->addr, sizeof(h->addr), "%s", value);
			h->use_unix = 1;
		} else if (!strcasecmp(name, "host")) {
			snprintf(h->addr, sizeof(h->addr), "%s", value);
			h->use_unix = 0;
		} else if (!strcasecmp(name, "port")) {
			h->port = (uint16_t)atoi(value);
		} else if (!strcasecmp(name, "user")) {
			snprintf(user, user_len, "%s", value);
		} else if (!strcasecmp(name, "password")) {
			snprintf(pass, pass_len, "%s", value);
		} else if (!strcasecmp(name, "query-timeout")) {
			if (query_timeout)
				*query_timeout = parse_ms(value, 3000);
		} else if (!strcasecmp(name, "tls-profile")) {
			/* v1.1 placeholder: parsed/stored but NOT used yet — the
			 * connection is still plain TCP/unix. See TNT_PROFILES_TLS_MAX. */
			snprintf(h->tls_profile, sizeof(h->tls_profile), "%s", value);
		} else if (!strcasecmp(name, "prepare")) {
			/* prepared statements (stage 2) for THIS host; in the inline
			 * profile form this also acts as the profile default. -1 =
			 * unset (inherit from the profile), resolved after parsing */
			h->prepare = parse_bool_attr(value, -1);
		} else if (!strcasecmp(name, "full-scan") || !strcasecmp(name, "init-sql")) {
			/* These are PROFILE-level parameters: they apply to every host
			 * of the profile (incl. failover reconnects) and must be placed
			 * on <profile>, not inside <host>. Accept-and-warn so a host-
			 * level typo does not silently vanish. */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: \"%s\" is a profile-level parameter; "
							  "move it to <profile %s> so it applies to all hosts\n",
							  name, h->addr[0] ? h->addr : "(inline)");
		}
	}
}

static void parse_profile(switch_xml_t xml, tnt_profile_cfg_t *p)
{
	const char *name = switch_xml_attr(xml, "name");
	const char *version = switch_xml_attr(xml, "version");
	const char *skip_index = switch_xml_attr(xml, "skip-index");
	switch_xml_t xml_hosts, xml_host, param;

	memset(p, 0, sizeof(*p));
	if (name)
		snprintf(p->name, sizeof(p->name), "%s", name);
	p->connect_timeout_ms = 5000;
	p->query_timeout_ms = 3000;
	p->ping_idle_s = 30;
	p->ping_timeout_s = 3;
	p->backoff_max_s = 30;
	p->pool_size = 1;			/* 1 = classic one-conn-per-handle */
	p->skip_index = (skip_index && !strcasecmp(skip_index, "true")) ? 1 : 0;
	/* FreeSWITCH core queries are full table scans by default and Tarantool
	 * forbids them unless enabled per session — see task 27. On by default. */
	p->full_scan = 1;

	/* profile-level params (also feed defaults for host-level ones) */
	for (param = switch_xml_child(xml, "param"); param; param = param->next) {
		const char *pn = switch_xml_attr(param, "name");
		const char *pv = switch_xml_attr(param, "value");

		if (!pn || !pv)
			continue;
		if (!strcasecmp(pn, "connect-timeout"))
			p->connect_timeout_ms = parse_ms(pv, p->connect_timeout_ms);
		else if (!strcasecmp(pn, "query-timeout"))
			p->query_timeout_ms = parse_ms(pv, p->query_timeout_ms);
		else if (!strcasecmp(pn, "ping-idle"))
			p->ping_idle_s = parse_ms(pv, p->ping_idle_s) / 1000;
		else if (!strcasecmp(pn, "ping-timeout"))
			p->ping_timeout_s = parse_ms(pv, p->ping_timeout_s) / 1000;
		else if (!strcasecmp(pn, "backoff-max"))
			p->backoff_max_s = parse_ms(pv, p->backoff_max_s) / 1000;
		else if (!strcasecmp(pn, "prepare"))
			p->prepare = parse_bool_attr(pv, 0);
		else if (!strcasecmp(pn, "pool-size")) {
			int ps = atoi(pv);

			p->pool_size = ps > 0 ? ps : 1;
			if (p->pool_size > TNT_POOL_MAX) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: profile '%s': pool-size %d exceeds the maximum %d, clamped\n",
								  p->name[0] ? p->name : "(unnamed)", ps, TNT_POOL_MAX);
				p->pool_size = TNT_POOL_MAX;
			}
		} else if (!strcasecmp(pn, "full-scan"))
			p->full_scan = parse_bool_attr(pv, 1);
		else if (!strcasecmp(pn, "init-sql"))
			snprintf(p->init_sql, sizeof(p->init_sql), "%s", pv);
		else if (!strcasecmp(pn, "skip-index-except"))
			parse_index_except(p, pv);
	}

	if (p->nindex_except > 0 && !p->skip_index) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: profile '%s': skip-index-except has no effect "
						  "(skip-index=\"false\")\n",
						  p->name[0] ? p->name : "(unnamed)");
	}

	/* inline form: params directly on <profile> */
	xml_hosts = switch_xml_child(xml, "hosts");
	if (xml_hosts) {
		/* multi-host form: version is per-<host>; the profile-level
		 * version attribute is ignored for connection purposes */
		int hskip = 0;

		for (xml_host = switch_xml_child(xml_hosts, "host"); xml_host; xml_host = xml_host->next) {
			tnt_host_cfg_t *h;
			const char *hv;
			char huser[64] = "";
			char hpass[128] = "";

			if (p->nhosts >= TNT_HOST_MAX) {
				hskip++;
				continue;
			}
			h = &p->hosts[p->nhosts];
			hv = switch_xml_attr(xml_host, "version");
			memset(h, 0, sizeof(*h));
			h->port = 3301;
			h->prepare = -1;	/* -1 = not set: inherit from the profile */
			if (hv)
				snprintf(h->version, sizeof(h->version), "%s", hv);
			parse_host_params(xml_host, h, &p->query_timeout_ms, huser, sizeof(huser), hpass, sizeof(hpass));
			if (huser[0])
				snprintf(p->username, sizeof(p->username), "%s", huser);
			if (hpass[0])
				snprintf(p->password, sizeof(p->password), "%s", hpass);
			p->nhosts++;
		}
		if (hskip) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: profile '%s': %d host(s) skipped, max is %d\n",
							  p->name[0] ? p->name : "(unnamed)", hskip, TNT_HOST_MAX);
		}
	} else {
		/* inline form */
		tnt_host_cfg_t *h = &p->hosts[0];
		const char *hn = switch_xml_attr(xml, "name");

		(void)hn;
		memset(h, 0, sizeof(*h));
		h->port = 3301;
		h->prepare = -1;		/* -1 = not set: inherit from the profile */
		if (version)
			snprintf(h->version, sizeof(h->version), "%s", version);
		parse_host_params(xml, h, &p->query_timeout_ms, p->username, sizeof(p->username),
						  p->password, sizeof(p->password));
		if (h->addr[0])
			p->nhosts = 1;
	}

	/* resolve inheritance: hosts without their own <param name="prepare"/>
		* take the profile default (already the same value in the inline form) */
	{
		int hi;

		for (hi = 0; hi < p->nhosts; hi++) {
			if (p->hosts[hi].prepare < 0)
				p->hosts[hi].prepare = p->prepare;
		}
	}
}

/* Runtime $${name} resolver for addField injections (FreeSWITCH globals). */
static const char *tnt_resolve_global(const char *name, void *ud)
{
	(void)ud;
	return switch_core_get_variable(name);
}

/* UUIDv7 generation.
 *
 * The core's uuidv7_new() is NOT exported from libfreeswitch.so (it lacks
 * SWITCH_DECLARE / visibility attribute and modules are built with
 * -fvisibility=hidden), so calling uuidv7_new_string() from a module ends
 * in "undefined symbol: uuidv7_new" at dlopen time. The header's low-level
 * primitives (uuidv7_generate / uuidv7_to_string) are static inline and
 * compile into the module, so we drive them directly with getentropy(). */
static int tnt_uuidv7(char *out /* 36 chars + NUL */)
{
	uint8_t uuid[16];
	uint8_t rnd[10];
	int8_t st;

	if (getentropy(rnd, sizeof(rnd)) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "mod_tarantool: getentropy failed: %s\n", strerror(errno));
		return -1;
	}
	st = uuidv7_generate(uuid, switch_time_now() / 1000, rnd, NULL);
	if (st < 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: uuidv7_generate failed: %d\n", (int)st);
		return -1;
	}
	uuidv7_to_string(uuid, out);
	return 0;
}

/* Warn about attributes the module does not understand. config typos are
 * otherwise silent: an unknown attr is simply never read. */
static void tnt_warn_unknown_attrs(switch_xml_t param, const char *const *allowed,
								   const char *what)
{
	char **ap;

	if (!param || !param->attr)
		return;
	for (ap = param->attr; ap[0]; ap += 2) {
		int i, known = 0;

		for (i = 0; allowed[i]; i++) {
			if (!strcasecmp(ap[0], allowed[i])) {
				known = 1;
				break;
			}
		}
		if (!known) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: %s: unknown attribute \"%s\" ignored\n",
							  what, ap[0]);
		}
	}
}

/* Build a pointer list into r->reserved (caller must keep r alive and
 * stable — no concurrent reload — for the returned pointers to stay valid). */
static int tnt_reserved_ptr_list(const tnt_rules_t *r, const char *out[], int max)
{
	int i, n = 0;

	if (!r)
		return 0;
	for (i = 0; i < r->nreserved && n < max; i++) {
		if (r->reserved[i][0])
			out[n++] = r->reserved[i];
	}
	return n;
}

/* Copy the reserved words into a caller-owned snapshot buffer so the list
 * survives releasing glob->mutex (e.g. during a concurrent reload). */
static int tnt_reserved_snapshot(const tnt_rules_t *r, char (*out)[TNT_RESERVED_WORD_LEN],
								 int max)
{
	int i, n = 0;

	if (!r)
		return 0;
	for (i = 0; i < r->nreserved && n < max; i++) {
		if (r->reserved[i][0]) {
			snprintf(out[n], TNT_RESERVED_WORD_LEN, "%s", r->reserved[i]);
			n++;
		}
	}
	return n;
}

/* Copy the first ${...} / $${...} token of sql into tok (NUL-terminated).
 * Returns 1 when a placeholder was found. */
static int first_placeholder(const char *sql, char *tok, size_t tokcap)
{
	const char *p = sql;

	while ((p = strchr(p, '$')) != NULL) {
		const char *start = (*p == '$' && *(p + 1) == '$') ? p + 1 : p;
		const char *e;

		if (strncmp(start, "${", 2)) {
			p++;
			continue;
		}
		e = strchr(start + 2, '}');
		if (!e)
			e = start + strlen(start);
		snprintf(tok, tokcap, "%.*s", (int)(e - start + 1), start);
		return 1;
	}
	return 0;
}

/* Expand dynamic variables in a <maintenance> <sql> body:
 *   ${now}                     -> (long) now
 *   ${epoch}                   -> (long) now
 *   ${hostname} ${switchname}  -> switch name
 *   ${strftime(<fmt>)}         -> current time formatted with <fmt>
 * String literals '...' are copied verbatim (expansion never touches quoted
 * content). On an unknown variable / strftime error the function returns -1
 * and copies the offending token into badvar; out is NUL-terminated. */
/* Build the offending-token diagnostic "${<name>}" ("${<name>" for an
 * unterminated placeholder) bounded by cap. The runtime precision keeps the
 * worst-case output at exactly cap bytes incl. NUL, so canonical builds with
 * -Werror=format-truncation stay quiet. */
static void tnt_maint_badvar(char *dst, size_t cap, const char *name, int closed)
{
	int prec;

	if (!dst)
		return;
	if (cap < 5) {
		if (cap)
			dst[0] = '\0';
		return;
	}
	prec = (int)cap - (closed ? 4 : 3);		/* "${" + ("}"?) + NUL */
	snprintf(dst, cap, closed ? "${%.*s}" : "${%.*s", prec, name);
}

static int tnt_maint_expand(const char *src, char *out, size_t cap,
							time_t now, char *badvar, size_t badvar_cap)
{
	size_t i = 0, o = 0, n = strlen(src);
	int in_str = 0;

	if (badvar && badvar_cap)
		badvar[0] = '\0';

	while (i < n) {
		char c = src[i];

		if (in_str) {
			if (o + 1 >= cap)
				goto trunc;
			out[o++] = c;
			if (c == '\'') {
				if (i + 1 < n && src[i + 1] == '\'') {
					if (o + 1 >= cap)
						goto trunc;
					out[o++] = src[++i];
				} else {
					in_str = 0;
				}
			}
			i++;
			continue;
		}

		if (c == '\'') {
			in_str = 1;
			if (o + 1 >= cap)
				goto trunc;
			out[o++] = c;
			i++;
			continue;
		}

		if (c == '$' && i + 1 < n && src[i + 1] == '{') {
			char name[128];
			char tbuf[128];
			const char *val;
			size_t e = i + 2, nl = 0;

			while (e < n && src[e] != '}' && nl + 1 < sizeof(name))
				name[nl++] = src[e++];
			name[nl] = '\0';
			if (e >= n) {
				if (badvar && badvar_cap)
					tnt_maint_badvar(badvar, badvar_cap, name, 0);
				return -1;
			}

			if (!strcmp(name, "now") || !strcmp(name, "epoch")) {
				snprintf(tbuf, sizeof(tbuf), "%ld", (long) now);
				val = tbuf;
			} else if (!strcmp(name, "hostname") || !strcmp(name, "switchname")) {
				val = switch_core_get_switchname();
			} else if (!strncmp(name, "strftime(", 9) && nl > 10 &&
					   name[nl - 1] == ')') {
				char fmt[64];
				switch_time_exp_t tm;
				switch_size_t retsize = 0;

				snprintf(fmt, sizeof(fmt), "%.*s", (int)(nl - 10), name + 9);
				switch_time_exp_lt(&tm, switch_time_now());
				if (switch_strftime_nocheck(tbuf, &retsize, sizeof(tbuf), fmt, &tm)
					!= SWITCH_STATUS_SUCCESS) {
					if (badvar && badvar_cap)
						tnt_maint_badvar(badvar, badvar_cap, name, 1);
					return -1;
				}
				val = tbuf;
			} else {
				if (badvar && badvar_cap)
					tnt_maint_badvar(badvar, badvar_cap, name, 1);
				return -1;
			}

			{
				size_t vl = strlen(val);

				if (o + vl + 1 > cap)
					goto trunc;
				memcpy(out + o, val, vl);
				o += vl;
			}
			i = e + 1;
			continue;
		}

		if (o + 1 >= cap)
			goto trunc;
		out[o++] = c;
		i++;
	}

	if (o + 1 >= cap)
		goto trunc;
	out[o] = '\0';
	return 0;

trunc:
	if (cap)
		out[cap - 1] = '\0';
	if (badvar && badvar_cap)
		snprintf(badvar, badvar_cap, "(output truncated)");
	return -1;
}

/* Parse one <param> of <primaryKey>/<primaryKeyAdd> into pf[]/npf.
	* Two forms are accepted:
	*   legacy    - <param table field [type] [core-uuid]/> (single field);
	*   composite - <param table><fields><field name [type] [core-uuid]/>...
	*             </fields></param> (1..TNT_PK_FIELDS_MAX fields).
	* gen_allowed: the section accepts generated fields (type/core-uuid on a
	* <field>); <primaryKey> does not - its fields only NAME existing columns.
	* legacy_default_type: applied to the legacy single-field form when the
	* type attribute is absent ("varchar(36)" - the historical pkadd default;
	* NULL for <primaryKey> - never generated).
	* Returns 1 when pf/npf are valid and the rule must be added. */
static int parse_pk_param(switch_xml_t param, const char *secname,
						  int gen_allowed, const char *legacy_default_type,
						  tnt_pk_field_t *pf, int *npf)
{
	const char *f = switch_xml_attr(param, "field");
	switch_xml_t fsec = switch_xml_child(param, "fields");
	int n = 0;

	*npf = 0;
	if (f && fsec) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_tarantool: <%s> 'field' and <fields> are mutually exclusive; param ignored\n",
						  secname);
		return 0;
	}
	if (fsec) {
		switch_xml_t fl;
		int bad = 0;

		for (fl = switch_xml_child(fsec, "field"); fl; fl = fl->next) {
			const char *nm = switch_xml_attr(fl, "name");
			const char *ty = switch_xml_attr(fl, "type");
			const char *cu = switch_xml_attr(fl, "core-uuid");
			static const char *const fa[] = { "name", "type", "core-uuid", NULL };
			int m;

			tnt_warn_unknown_attrs(fl, fa, "field");
			if (!gen_allowed && (ty || cu)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <%s> field '%s': 'type'/'core-uuid' are "
								  "meaningless here; ignored\n", secname, nm ? nm : "?");
				ty = NULL;
				cu = NULL;
			}
			if (!nm || !nm[0]) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <%s>: <field> without a name ignored\n", secname);
				continue;
			}
			for (m = 0; m < n; m++) {
				if (!strcmp(pf[m].field, nm)) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
									  "mod_tarantool: <%s>: duplicate PK field '%s'; param rejected\n",
									  secname, nm);
					bad = 1;
					break;
				}
			}
			if (bad)
				break;
			if (n >= TNT_PK_FIELDS_MAX) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
								  "mod_tarantool: <%s>: field '%s' exceeds TNT_PK_FIELDS_MAX (%d); "
								  "param rejected\n", secname, nm, TNT_PK_FIELDS_MAX);
				bad = 1;
				break;
			}
			snprintf(pf[n].field, sizeof(pf[n].field), "%s", nm);
			snprintf(pf[n].type, sizeof(pf[n].type), "%s", ty ? ty : "");
			pf[n].core_uuid = cu ? parse_bool_attr(cu, 0) : -1;
			n++;
		}
		if (bad)
			return 0;
		if (n == 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
							  "mod_tarantool: <%s>: empty <fields>; param ignored\n", secname);
			return 0;
		}
		*npf = n;
		return 1;
	}
	if (f && f[0]) {
		const char *ty = switch_xml_attr(param, "type");
		const char *cu = switch_xml_attr(param, "core-uuid");

		snprintf(pf[0].field, sizeof(pf[0].field), "%s", f);
		snprintf(pf[0].type, sizeof(pf[0].type), "%s",
				 ty ? ty : (legacy_default_type ? legacy_default_type : ""));
		pf[0].core_uuid = cu ? parse_bool_attr(cu, 0) : -1;
		*npf = 1;
		return 1;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					  "mod_tarantool: <%s>: param without 'field' or <fields> ignored\n", secname);
	return 0;
}

static void parse_rule_tables(switch_xml_t xml, tnt_global_t *g)
{
	switch_xml_t sec, param;

	for (sec = switch_xml_child(xml, "reserved"); sec; sec = sec->next) {
		for (param = switch_xml_child(sec, "param"); param; param = param->next) {
			const char *nm = switch_xml_attr(param, "name");
			static const char *const a[] = { "name", NULL };

			tnt_warn_unknown_attrs(param, a, "reserved");
			if (nm && tnt_rules_add_reserved(&g->rules, nm) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <reserved> word '%s' ignored "
								  "(empty or limit %d reached)\n",
								  nm, TNT_RESERVED_MAX);
			}
		}
	}

	/* <intColumns>: numeric columns that may arrive as QUOTED string literals
	 * ('1791322069') from the FreeSWITCH core. The type attribute is checked
	 * at load/reload time — an unknown type is reported to the console and
	 * the entry is skipped. */
	for (sec = switch_xml_child(xml, "intColumns"); sec; sec = sec->next) {
		for (param = switch_xml_child(sec, "param"); param; param = param->next) {
			const char *tb = switch_xml_attr(param, "table");
			const char *fd = switch_xml_attr(param, "field");
			const char *ty = switch_xml_attr(param, "type");
			static const char *const a[] = { "table", "field", "type", NULL };

			tnt_warn_unknown_attrs(param, a, "intColumns");
			if (!ty || !tnt_intcol_cast_for_type(ty)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <intColumns> %s.%s: unknown type '%s' "
								  "(INTEGER/INT/BIGINT/SMALLINT/TINYINT/MEDIUMINT/NUMBER/"
								  "DOUBLE/REAL/FLOAT/DECIMAL/NUMERIC), entry ignored\n",
								  tb ? tb : "?", fd ? fd : "?", ty ? ty : "(missing)");
				continue;
			}
			if (tnt_rules_add_intcol(&g->rules, tb, fd, ty) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <intColumns> %s.%s ignored "
								  "(empty names or limit %d reached)\n",
								  tb ? tb : "?", fd ? fd : "?", TNT_INTCOL_MAX);
			}
		}
	}

	/* <views><view name="..."><![CDATA[ SELECT body ]]></view></views>:
		* Tarantool has no VIEW, so every core SELECT with "FROM <name>" is
		* rewritten into "FROM (<body>) AS <name>" (see expand_view_select). */
	for (sec = switch_xml_child(xml, "views"); sec; sec = sec->next) {
		switch_xml_t view;

		for (view = switch_xml_child(sec, "view"); view; view = view->next) {
			const char *nm = switch_xml_attr(view, "name");
			const char *body = switch_xml_txt(view);
			size_t blen = body ? strlen(body) : 0;
			char vreason[128];
			int rc;
			static const char *const a[] = { "name", NULL };

			tnt_warn_unknown_attrs(view, a, "views/view");
			/* dynamic placeholders make no sense in a VIEW body (they would
			 * freeze at load time) — reject them with the token shown */
			if (nm && body) {
				char ph[64];

				if (first_placeholder(body, ph, sizeof(ph))) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "mod_tarantool: <views> '%s': placeholder '%s' is not "
									  "allowed in view bodies, view NOT applied\n", nm, ph);
					continue;
				}
			}
			/* a view body substitutes a whole VIEW: it must be ONE valid
			 * SELECT — reject garbage / composite SQL with a console warning */
			if (nm && body && tnt_sql_validate(body, 1, vreason, sizeof(vreason))) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <views> '%s': invalid SQL, "
								  "view NOT applied: %s\n",
								  nm, vreason);
				continue;
			}
			rc = (nm && body) ? tnt_rules_add_view(&g->rules, nm, body) : -1;
			if (rc == 0)
				continue;
			if (rc == -2) {
				/* hard error: refuse the whole configuration */
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
								  "mod_tarantool: <views> '%s': body %u bytes exceeds limit %d "
								  "-- configuration rejected\n",
								  nm ? nm : "?", (unsigned)blen, TNT_VIEW_BODY_LEN);
				tnt_cfg_view_fatal = 1;
			} else if (rc == -3) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <views> '%s' ignored: view limit %d reached\n",
								  nm ? nm : "?", TNT_VIEWS_MAX);
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <views> entry ignored (empty name or body)\n");
			}
		}
	}

	for (sec = switch_xml_child(xml, "primaryKey"); sec; sec = sec->next) {
		for (param = switch_xml_child(sec, "param"); param; param = param->next) {
			const char *t = switch_xml_attr(param, "table");
			static const char *const a[] = { "table", "field", NULL };
			tnt_pk_field_t pf[TNT_PK_FIELDS_MAX];
			int npf;

			tnt_warn_unknown_attrs(param, a, "primaryKey");
			if (t && parse_pk_param(param, "primaryKey", 0, NULL, pf, &npf))
				tnt_rules_add_pk(&g->rules, t, pf, npf);
		}
	}
	for (sec = switch_xml_child(xml, "primaryKeyAdd"); sec; sec = sec->next) {
		for (param = switch_xml_child(sec, "param"); param; param = param->next) {
			const char *t = switch_xml_attr(param, "table");
			static const char *const a[] = { "table", "field", "type",
				"core-uuid", NULL };
			tnt_pk_field_t pf[TNT_PK_FIELDS_MAX];
			int npf;

			tnt_warn_unknown_attrs(param, a, "primaryKeyAdd");
			/* legacy single-field form without 'type' keeps the historical
			 * default of varchar(36); in the composite form an absent type
			 * means "value not generated" (DDL column or <addField>) */
			if (t && parse_pk_param(param, "primaryKeyAdd", 1, "varchar(36)", pf, &npf))
				tnt_rules_add_pkadd(&g->rules, t, pf, npf);
		}
	}
	for (sec = switch_xml_child(xml, "addField"); sec; sec = sec->next) {
		for (param = switch_xml_child(sec, "param"); param; param = param->next) {
			const char *t = switch_xml_attr(param, "table");
			const char *f = switch_xml_attr(param, "field");
			const char *ty = switch_xml_attr(param, "type");
			const char *nl = switch_xml_attr(param, "isNull");
			const char *df = switch_xml_attr(param, "default");
			const char *vl = switch_xml_attr(param, "value");
			const char *il = switch_xml_attr(param, "in-line");
			static const char *const a[] = { "table", "field", "type",
				"isNull", "default", "value", "in-line", NULL };

			tnt_warn_unknown_attrs(param, a, "addField");
			if (t && f)
				tnt_rules_add_field(&g->rules, t, f, ty ? ty : "STRING",
									parse_bool_attr(nl, 1), df ? df : "",
									vl ? vl : "", parse_bool_attr(il, 0));
		}
	}

	/* <primaryKeyAdd> fields with an empty type take their value from
		* <addField>; a PK part can never be NULL - reject the whole rule when
		* the covering <addField> is nullable or valueless */
	{
		int i, k, m;

		for (i = 0; i < g->rules.npkadd; i++) {
			tnt_pk_rule_t *rp = &g->rules.pkadd[i];
			int bad = 0;

			for (k = 0; k < rp->nfields && !bad; k++) {
				if (rp->f[k].type[0])
					continue;		/* generated: value is always present */
				for (m = 0; m < g->rules.nfields; m++) {
					if (!strcmp(g->rules.fields[m].table, rp->table) &&
						!strcmp(g->rules.fields[m].field, rp->f[k].field)) {
						if (g->rules.fields[m].is_null || !g->rules.fields[m].value[0]) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
											  "mod_tarantool: <primaryKeyAdd> table '%s': PK field "
											  "'%s' comes from a nullable/valueless <addField>; "
											  "a PK part cannot be NULL - rule rejected\n",
											  rp->table, rp->f[k].field);
							bad = 1;
						}
						break;
					}
				}
			}
			if (bad) {
				memmove(&g->rules.pkadd[i], &g->rules.pkadd[i + 1],
						(size_t)(g->rules.npkadd - i - 1) * sizeof(g->rules.pkadd[0]));
				g->rules.npkadd--;
				i--;
			}
		}
	}
}

/* 1 if a profile with this name exists in the freshly parsed snapshot. */
static int tnt_maint_profile_exists(const tnt_global_t *g, const char *name)
{
	int i;

	for (i = 0; i < g->nprofiles; i++) {
		if (!strcasecmp(g->profiles[i].name, name))
			return 1;
	}
	return 0;
}

/* <maintenance interval="120" enable="true"><sql profile="local">...</sql></maintenance>.
	* Effective status: enable attribute (default FALSE) AND interval > 0 AND at
	* least one <sql> whose profile exists in this very configuration. Entries
	* with an unknown profile / empty / oversized body are dropped with WARNING. */
static void parse_maintenance(switch_xml_t cfg, tnt_global_t *g)
{
	switch_xml_t sec, sql;
	const char *en, *iv;
	int want_enable, interval = 0;
	int valid = 0, skipped = 0;
	static const char *const sa[] = { "interval", "enable", NULL };
	static const char *const qa[] = { "profile", NULL };

	g->nmaint_sql = 0;
	g->maint_interval = 0;
	g->maint_enabled = 0;

	if (!(sec = switch_xml_child(cfg, "maintenance")))
		return;
	tnt_warn_unknown_attrs(sec, sa, "maintenance");

	en = switch_xml_attr(sec, "enable");
	want_enable = en ? parse_bool_attr(en, 0) : 0;
	iv = switch_xml_attr(sec, "interval");
	if (iv) {
		interval = atoi(iv);
		if (interval != 0 && interval < TNT_MAINT_MIN_INTERVAL) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> interval %d below minimum %d, clamped\n",
							  interval, TNT_MAINT_MIN_INTERVAL);
			interval = TNT_MAINT_MIN_INTERVAL;
		} else if (interval > TNT_MAINT_MAX_INTERVAL) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> interval %d above maximum %d, clamped\n",
							  interval, TNT_MAINT_MAX_INTERVAL);
			interval = TNT_MAINT_MAX_INTERVAL;
		}
	}
	g->maint_interval = interval;

	if (!want_enable || interval == 0)
		return;				/* explicitly disabled */

	for (sql = switch_xml_child(sec, "sql"); sql; sql = sql->next) {
		const char *pr = switch_xml_attr(sql, "profile");
		const char *body = switch_xml_txt(sql);
		size_t blen = body ? strlen(body) : 0;

		tnt_warn_unknown_attrs(sql, qa, "maintenance/sql");
		if (!pr || !pr[0]) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> <sql> without profile ignored\n");
			skipped++;
			continue;
		}
		if (!tnt_maint_profile_exists(g, pr)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> <sql> references unknown profile '%s' ignored\n",
							  pr);
			skipped++;
			continue;
		}
		if (!body || !body[0]) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> <sql> (profile '%s') has empty body ignored\n",
							  pr);
			skipped++;
			continue;
		}
		if (blen >= TNT_MAINT_SQL_LEN) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> <sql> (profile '%s') body %u bytes exceeds %d ignored\n",
							  pr, (unsigned)blen, TNT_MAINT_SQL_LEN);
			skipped++;
			continue;
		}
		{
			char sample[TNT_MAINT_SQL_LEN];
			char badvar[128];
			char mreason[128];
			time_t tnow = switch_epoch_time_now(NULL);

			/* expand dynamic variables with a sample time: an unknown ${...}
			 * (or a strftime error) makes the SQL unusable — the offending
			 * token and the SQL line are reported to the console */
			if (tnt_maint_expand(body, sample, sizeof(sample), tnow,
								 badvar, sizeof(badvar)) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <maintenance> <sql> (profile '%s'): "
								  "invalid SQL, entry NOT applied: unknown maintenance "
								  "variable '%s'\n  sql: %.1024s\n",
								  pr, badvar, body);
				skipped++;
				continue;
			}
			if (tnt_sql_validate(sample, 0, mreason, sizeof(mreason))) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: <maintenance> <sql> (profile '%s'): "
								  "invalid SQL, entry NOT applied: %s\n  sql: %.1024s\n",
								  pr, mreason, body);
				skipped++;
				continue;
			}
		}
		if (g->nmaint_sql >= TNT_MAINT_MAX) {
			skipped++;
			continue;
		}
		snprintf(g->maint_sql[g->nmaint_sql].profile,
				 sizeof(g->maint_sql[g->nmaint_sql].profile), "%s", pr);
		memcpy(g->maint_sql[g->nmaint_sql].sql, body, blen + 1);
		g->nmaint_sql++;
		valid = 1;
	}

	if (skipped) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: <maintenance> dropped %d sql entry/entries "
						  "(limit %d, unknown profile, empty, oversized or invalid SQL body)\n",
						  skipped, TNT_MAINT_MAX);
	}
	g->maint_enabled = valid;
	if (g->maint_enabled) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "mod_tarantool: <maintenance> enabled: interval=%ds, %d sql entr%s\n",
						  g->maint_interval, g->nmaint_sql,
						  g->nmaint_sql == 1 ? "y" : "ies");
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: <maintenance> NOT active: enable='%s', interval=%d, valid sql=%d\n",
						  want_enable ? "true" : "false", g->maint_interval, valid);
	}
}

static switch_status_t parse_config(switch_xml_t cfg, tnt_global_t *g)
{
	switch_xml_t settings, profiles, p, param;
	const char *defact = NULL;

	memset(g, 0, sizeof(*g));
	tnt_rules_init(&g->rules);
	g->default_action_add = 1;
	g->uuid_default_32[0] = '\0';
	g->uuid_default_210[0] = '\0';
	g->ping_idle_ms = 30000;
	g->ping_timeout_ms = 3000;
	g->reconnect_ms = 5000;
	g->cache_cfg = 1;			/* translate cache enabled by default */
	g->cb_mode = CB_MODE_OFF;	/* circuit breaker disabled by default */
	g->cb_failure_threshold = CB_FAIL_THRESHOLD_DEFAULT;
	g->cb_timeout_ms = CB_TIMEOUT_MS_DEFAULT;

	settings = switch_xml_child(cfg, "settings");
	if (settings) {
		for (param = switch_xml_child(settings, "param"); param; param = param->next) {
			const char *name = switch_xml_attr(param, "name");
			const char *value = switch_xml_attr(param, "value");

			if (!name || !value)
				continue;
			if (!strcasecmp(name, "default-action")) {
				defact = value;
			} else if (!strncasecmp(name, "primaryKeyAddDefault-", 21)) {
				const char *ver = name + 21;

				if (!strncmp(ver, "3.", 2))
					snprintf(g->uuid_default_32, sizeof(g->uuid_default_32), "%s", value);
				else if (!strncmp(ver, "2.", 2))
					snprintf(g->uuid_default_210, sizeof(g->uuid_default_210), "%s", value);
			} else if (!strcasecmp(name, "ping-idle")) {
				g->ping_idle_ms = parse_ms(value, g->ping_idle_ms);
			} else if (!strcasecmp(name, "ping-timeout")) {
				g->ping_timeout_ms = parse_ms(value, g->ping_timeout_ms);
			} else if (!strcasecmp(name, "reconnect-interval")) {
				g->reconnect_ms = parse_ms(value, g->reconnect_ms);
			} else if (!strcasecmp(name, "debug")) {
				g->debug = parse_bool_attr(value, 0);
			} else if (!strcasecmp(name, "cache")) {
				/* translate-cache kill switch ("if in doubt, turn it
				 * off"); applied hot on reload as well */
				g->cache_cfg = parse_bool_attr(value, 1);
			} else if (!strcasecmp(name, "cb-mode")) {
				/* shared circuit breaker: off | wait | fast */
				if (!strcasecmp(value, "off"))
					g->cb_mode = CB_MODE_OFF;
				else if (!strcasecmp(value, "wait"))
					g->cb_mode = CB_MODE_WAIT;
				else if (!strcasecmp(value, "fast"))
					g->cb_mode = CB_MODE_FAST;
				else
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "mod_tarantool: unknown cb-mode '%s' "
									  "(off|wait|fast), using off\n", value);
			} else if (!strcasecmp(name, "cb-failure-threshold")) {
				g->cb_failure_threshold = atoi(value);
			} else if (!strcasecmp(name, "cb-timeout")) {
				g->cb_timeout_ms = parse_ms(value, CB_TIMEOUT_MS_DEFAULT);
			}
		}
	}
	if (defact) {
		if (!strcasecmp(defact, "none"))
			g->default_action_add = 0;
	}

	profiles = switch_xml_child(cfg, "profiles");
	if (profiles) {
		int skipped = 0;

		for (p = switch_xml_child(profiles, "profile"); p; p = p->next) {
			if (g->nprofiles >= TNT_PROFILES_MAX) {
				skipped++;
				continue;
			}
			parse_profile(p, &g->profiles[g->nprofiles]);
			if (g->profiles[g->nprofiles].nhosts > 0)
				g->nprofiles++;
		}
		if (skipped) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: %d profile(s) skipped, max is %d\n",
							  skipped, TNT_PROFILES_MAX);
		}
	}

	/* <tls><profile> entries (v1.1 placeholder, parsed for forward compat) */
	{
		switch_xml_t tls = switch_xml_child(cfg, "tls");

		if (tls) {
			int skipped = 0;
			switch_xml_t tp;

			for (tp = switch_xml_child(tls, "profile"); tp; tp = tp->next) {
				tnt_tls_profile_t *t;
				switch_xml_t tparam;
				const char *tname = switch_xml_attr(tp, "name");

				if (g->ntls_profiles >= TNT_PROFILES_TLS_MAX) {
					skipped++;
					continue;
				}
				t = &g->tls_profiles[g->ntls_profiles];
				memset(t, 0, sizeof(*t));
				if (tname)
					snprintf(t->name, sizeof(t->name), "%s", tname);
				for (tparam = switch_xml_child(tp, "param"); tparam; tparam = tparam->next) {
					const char *pn = switch_xml_attr(tparam, "name");
					const char *pv = switch_xml_attr(tparam, "value");

					if (!pn || !pv)
						continue;
					if (!strcasecmp(pn, "ca-file"))
						snprintf(t->ca_file, sizeof(t->ca_file), "%s", pv);
					else if (!strcasecmp(pn, "cert-file"))
						snprintf(t->cert_file, sizeof(t->cert_file), "%s", pv);
					else if (!strcasecmp(pn, "key-file"))
						snprintf(t->key_file, sizeof(t->key_file), "%s", pv);
					else if (!strcasecmp(pn, "verify"))
						t->verify = parse_bool_attr(pv, 1);
					else if (!strcasecmp(pn, "verify-host"))
						t->verify_host = parse_bool_attr(pv, 1);
					else if (!strcasecmp(pn, "min-version"))
						snprintf(t->min_version, sizeof(t->min_version), "%s", pv);
				}
				g->ntls_profiles++;
			}
			if (skipped) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: %d tls profile(s) skipped, max is %d\n",
								  skipped, TNT_PROFILES_TLS_MAX);
			}
		}
	}

	parse_rule_tables(cfg, g);
	parse_maintenance(cfg, g);

	/* a <views> body larger than TNT_VIEW_BODY_LEN poisons the whole
	 * configuration: refuse it so load aborts / reload keeps the old one */
	if (tnt_cfg_view_fatal)
		return SWITCH_STATUS_FALSE;

	return SWITCH_STATUS_SUCCESS;
}

/* Open the module config DIRECTLY from its own file, bypassing
 * switch_xml_open_cfg()/the global MAIN_XML_ROOT tree entirely.
 *
 * Why: switch_xml_open_cfg() returns nodes that live INSIDE FreeSWITCH's
 * global config tree. Freeing the located <configuration> node with
 * switch_xml_free(cfg) corrupts MAIN_XML_ROOT, and any later XML access
 * (this module's reload, other modules, reloadxml) dies in libc memcmp
 * (see promts/FS_XML_CONFIG_OWNERSHIP_GUIDE.md). Parsing our own file
 * yields a fully INDEPENDENT tree: no shared state, immune to other
 * modules' bugs, and switch_xml_free() on it is always safe. The returned
 * tree's root IS the <configuration> element. */
static switch_xml_t tnt_cfg_open(void)
{
	switch_xml_t xml;
	char path[1024];

	if (zstr(SWITCH_GLOBAL_dirs.conf_dir)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "mod_tarantool: config directory not initialized\n");
		return NULL;
	}
	snprintf(path, sizeof(path), "%s%sautoload_configs%starantool.conf.xml",
			 SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR, SWITCH_PATH_SEPARATOR);

	if (!(xml = switch_xml_parse_file(path))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "mod_tarantool: cannot open %s\n", path);
		return NULL;
	}
	/* A parse error does NOT yield NULL here: switch_xml_parse_str() returns
	 * a partially built tree whose root carries the message from
	 * switch_xml_err(). Reading sections off such a tree walks garbage, so
	 * reject it explicitly. */
	if (!zstr(switch_xml_error(xml))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "mod_tarantool: invalid config XML %s: %s\n", path, switch_xml_error(xml));
		switch_xml_free(xml);
		return NULL;
	}
	return xml;
}

/* Pick the UUID default for a host version branch; defined near
 * tnt_handle_new, forward-declared for use by the config_load hot-reload. */
static void tnt_rules_set_uuid_default(tnt_rules_t *r, const tnt_profile_cfg_t *p);

/* re-read configuration into a fresh snapshot (used by load and reload).
 * All heavy structures (profiles, TLS profiles, rules incl. view bodies)
 * live on the heap inside *ng; the swap below copies them straight into
 * glob while ng is still alive, so NO large struct is ever placed on the
 * stack (module load happens on threads with limited stack sizes). */
static switch_status_t config_load(void)
{
	switch_xml_t cfg = NULL;
	tnt_global_t *ng;

	tnt_cfg_view_fatal = 0;		/* re-arm for every parse attempt */
	if (!(cfg = tnt_cfg_open()))
		return SWITCH_STATUS_FALSE;

	ng = (tnt_global_t *)malloc(sizeof(*ng));
	if (!ng) {
		switch_xml_free(cfg);
		return SWITCH_STATUS_FALSE;
	}
	if (parse_config(cfg, ng) != SWITCH_STATUS_SUCCESS) {
		free(ng);
		switch_xml_free(cfg);
		return SWITCH_STATUS_FALSE;
	}
	switch_xml_free(cfg);

	/* atomically swap the global snapshot */
	switch_mutex_lock(glob->mutex);
	memcpy(glob->profiles, ng->profiles, sizeof(glob->profiles));
	glob->nprofiles = ng->nprofiles;
	memcpy(glob->tls_profiles, ng->tls_profiles, sizeof(glob->tls_profiles));
	glob->ntls_profiles = ng->ntls_profiles;
	glob->rules = ng->rules;
	glob->ping_idle_ms = ng->ping_idle_ms;
	glob->ping_timeout_ms = ng->ping_timeout_ms;
	glob->reconnect_ms = ng->reconnect_ms;
	__atomic_store_n(&glob->debug, ng->debug, __ATOMIC_RELEASE);
	glob->cache_cfg = ng->cache_cfg;
	glob->cb_mode = ng->cb_mode;
	glob->cb_failure_threshold = ng->cb_failure_threshold;
	glob->cb_timeout_ms = ng->cb_timeout_ms;
	/* <maintenance> config: parsed into ng, must reach the live glob — the
	 * scheduler thread and "maintenance show" read glob. Runtime counters
	 * (maint_last_run_mono / maint_runs) live in glob and survive reload. */
	glob->maint_interval = ng->maint_interval;
	glob->maint_enabled = ng->maint_enabled;
	glob->nmaint_sql = ng->nmaint_sql;
	memcpy(glob->maint_sql, ng->maint_sql, sizeof(glob->maint_sql));
	snprintf(glob->uuid_default_32, sizeof(glob->uuid_default_32), "%s",
			 ng->uuid_default_32[0] ? ng->uuid_default_32 : "uuid7()");
	snprintf(glob->uuid_default_210, sizeof(glob->uuid_default_210), "%s",
			 ng->uuid_default_210[0] ? ng->uuid_default_210 : "uuid()");

	/* hot-reload: rules now propagate LAZILY. Every handle keeps its
	 * rules_epoch; the first SQL call that sees a stale epoch refreshes
	 * itself (tnt_handle_rules_refresh), so there is no O(N) walk with a
	 * lock round-trip per handle on the reload path, and no registry limit
	 * can make a connection miss the new rules. */
	__atomic_add_fetch(&glob->rules_epoch, 1, __ATOMIC_RELEASE);
	switch_mutex_unlock(glob->mutex);

	/* circuit breaker: push the <settings> parameters into the shared
	 * per-host registry (hot on reload; state/counters are NOT reset) */
	tnt_cb_configure((cb_mode_t)glob->cb_mode, glob->cb_failure_threshold,
					 glob->cb_timeout_ms);

	/* translate cache: new epoch invalidates every entry; the config value
	 * also re-arms the runtime switch */
	switch_mutex_lock(glob->cache_mutex);
	tnt_tcache_invalidate(&glob->tcache);
	glob->tcache.enabled = glob->cache_cfg;
	switch_mutex_unlock(glob->cache_mutex);

	free(ng);

	/* wake the <maintenance> thread so enable/interval/<sql> changes take
	 * effect right away (the loop re-reads the snapshot on the next pass) */
	__atomic_store_n(&maint_wakeup, 1, __ATOMIC_RELEASE);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "mod_tarantool: loaded %d profile(s), %d pk, %d pkadd, %d field rules, "
					  "rules epoch -> %u (handles refresh lazily), cache %s\n",
					  glob->nprofiles, glob->rules.npk, glob->rules.npkadd, glob->rules.nfields,
					  glob->rules_epoch, glob->cache_cfg ? "enabled" : "disabled");
	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* database interface callbacks                                        */
/* ------------------------------------------------------------------ */

static tnt_profile_cfg_t *find_profile_locked(const char *name)
{
	int i;

	for (i = 0; i < glob->nprofiles; i++) {
		if (!strcasecmp(glob->profiles[i].name, name))
			return &glob->profiles[i];
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* debug tracing + active-handle registry                              */
/* ------------------------------------------------------------------ */

static int tnt_debug_active(const char *profile_name)
{
	/* glob->debug is flipped by 'tarantool debug on|off' under glob->mutex;
	 * read it atomically (this runs on the hot SQL path). */
	if (!glob || !__atomic_load_n(&glob->debug, __ATOMIC_RELAXED))
		return 0;
	/* debug_profile is a plain 64-byte string written under glob->mutex; a
	 * concurrent write can tear it, which at worst selects the wrong log
	 * filter - never taken under glob->mutex here to keep the hot path
	 * lock-free. */
	if (glob->debug_profile[0] && strcasecmp(glob->debug_profile, profile_name))
		return 0;
	return 1;
}

static void tnt_debug_log(const char *profile_name, const char *kind,
						  const char *file, const char *func, int line, const char *sql)
{
	size_t n;

	if (!sql)
		sql = "";
	n = strlen(sql);
	if (n > 1024) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
						  "mod_tarantool [DEBUG]: profile=%s %s %s:%d %s\n  sql: %.*s... (%u bytes total)\n",
						  profile_name, kind, file ? file : "?", line, func ? func : "?",
						  (int)1024, sql, (unsigned)n);
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
						  "mod_tarantool [DEBUG]: profile=%s %s %s:%d %s\n  sql: %s\n",
						  profile_name, kind, file ? file : "?", line, func ? func : "?", sql);
	}
}

static void tnt_handle_register(tnt_handle_t *h)
{
	if (!glob)
		return;
	switch_mutex_lock(glob->mutex);
	if (glob->nhandles < TNT_HANDLES_MAX) {
		glob->handles[glob->nhandles++] = h;
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: handle registry full (%d), connection '%s' not tracked\n",
						  TNT_HANDLES_MAX, h->profile_name);
	}
	switch_mutex_unlock(glob->mutex);
}

static void tnt_handle_unregister(tnt_handle_t *h)
{
	int i;

	if (!glob)
		return;
	switch_mutex_lock(glob->mutex);
	for (i = 0; i < glob->nhandles; i++) {
		if (glob->handles[i] == h) {
			glob->handles[i] = glob->handles[glob->nhandles - 1];
			glob->nhandles--;
			break;
		}
	}
	switch_mutex_unlock(glob->mutex);
}

/* Pick the UUID default for the active host's version branch (3.x -> uuid7(),
 * 2.10 -> uuid()). Called at handle_new and on every hot-reload rules swap. */
static void tnt_rules_set_uuid_default(tnt_rules_t *r, const tnt_profile_cfg_t *p)
{
	const char *ver = p->hosts[0].version;

	if (ver && !strncmp(ver, "3.", 2))
		snprintf(r->uuid_default, sizeof(r->uuid_default), "%s",
				 glob->uuid_default_32[0] ? glob->uuid_default_32 : "uuid7()");
	else
		snprintf(r->uuid_default, sizeof(r->uuid_default), "%s",
				 glob->uuid_default_210[0] ? glob->uuid_default_210 : "uuid()");
}

static switch_status_t tnt_handle_new(switch_cache_db_database_interface_options_t opts,
									  switch_database_interface_handle_t **dih)
{
	tnt_handle_t *h;
	const char *pname = opts.connection_string;
	tnt_profile_cfg_t *prof;
	int i;

	if (!dih)
		return SWITCH_STATUS_FALSE;
	*dih = NULL;
	if (zstr(pname))
		pname = "local";

	h = (tnt_handle_t *)calloc(1, sizeof(*h));
	if (!h)
		return SWITCH_STATUS_FALSE;

	snprintf(h->profile_name, sizeof(h->profile_name), "%s", pname);
	h->auto_commit = SWITCH_TRUE;

	switch_mutex_lock(glob->mutex);
	prof = find_profile_locked(pname);
	if (!prof) {
		switch_mutex_unlock(glob->mutex);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_tarantool: profile '%s' not found in config\n", pname);
		free(h);
		return SWITCH_STATUS_FALSE;
	}
	h->profile = *prof;
	/* immutable rules snapshot: the exec path reads it without any lock,
	 * reloads atomically swap in a fresh copy and retire the old one */
	h->rules = (tnt_rules_t *)malloc(sizeof(*h->rules));
	if (!h->rules) {
		switch_mutex_unlock(glob->mutex);
		free(h);
		return SWITCH_STATUS_FALSE;
	}
	*h->rules = glob->rules;
	__atomic_store_n(&h->rules_epoch, glob->rules_epoch, __ATOMIC_RELAXED);
	/* pick the UUID default per the active host's version branch */
	tnt_rules_set_uuid_default(h->rules, &h->profile);
	/* propagate timeouts */
	if (!h->profile.ping_idle_s)
		h->profile.ping_idle_s = glob->ping_idle_ms / 1000;
	if (!h->profile.ping_timeout_s)
		h->profile.ping_timeout_s = glob->ping_timeout_ms / 1000;
	switch_mutex_unlock(glob->mutex);

	/* pool size: config value clamped to [1, TNT_POOL_MAX] */
	h->pool_size = h->profile.pool_size;
	if (h->pool_size < 1)
		h->pool_size = 1;
	if (h->pool_size > TNT_POOL_MAX)
		h->pool_size = TNT_POOL_MAX;

	/* open the pool: at least the first connection must succeed; a later
	 * failure only shrinks the pool (the handle stays usable) */
	for (i = 0; i < h->pool_size; i++) {
		tnt_session_init(&h->sessions[i], &h->profile);
		if (tnt_session_open(&h->sessions[i]) < 0) {
			if (i == 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "mod_tarantool: cannot connect to profile '%s' (%s)\n",
								  pname, tnt_conn_last_error(&h->sessions[0].conn));
				free(h->rules);
				free(h);
				return SWITCH_STATUS_FALSE;
			}
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: profile '%s': connection %d/%d failed (%s) - pool shrunk to %d\n",
							  pname, i + 1, h->pool_size,
							  tnt_conn_last_error(&h->sessions[i].conn), i);
			break;
		}
	}
	h->pool_size = i;
	h->created_mono = switch_micro_time_now() / 1000;

	/* per-handle lock: SHORT critical sections only (session pick, tx
	 * pinning, first-callsite recording, CLI access). SQL execution is
	 * serialized by the per-connection locks below, so pool_size>1 runs
	 * statements in parallel. */
	if (glob && glob->pool &&
		switch_mutex_init(&h->lock, SWITCH_MUTEX_NESTED, glob->pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "mod_tarantool: cannot init handle mutex for profile '%s'\n", pname);
		for (i = 0; i < h->pool_size; i++)
			tnt_session_close(&h->sessions[i]);
		free(h->rules);
		free(h);
		return SWITCH_STATUS_FALSE;
	}

	/* per-connection mutexes: created once, survive reconnects (the conn
	 * object itself is memset by tnt_conn_init on every reconnect) */
	for (i = 0; i < h->pool_size; i++) {
		if (glob && glob->pool &&
			switch_mutex_init(&h->conn_locks[i], SWITCH_MUTEX_NESTED, glob->pool) != SWITCH_STATUS_SUCCESS) {
			int j;

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "mod_tarantool: cannot init connection mutex for profile '%s'\n", pname);
			for (j = 0; j < i; j++)
				switch_mutex_destroy(h->conn_locks[j]);
			for (j = 0; j < h->pool_size; j++)
				tnt_session_close(&h->sessions[j]);
			switch_mutex_destroy(h->lock);
			free(h->rules);
			free(h);
			return SWITCH_STATUS_FALSE;
		}
	}

	*dih = (switch_database_interface_handle_t *)calloc(1, sizeof(**dih));
	if (!*dih) {
		for (i = 0; i < h->pool_size; i++) {
			switch_mutex_destroy(h->conn_locks[i]);
			tnt_session_close(&h->sessions[i]);
		}
		switch_mutex_destroy(h->lock);
		free(h->rules);
		free(h);
		return SWITCH_STATUS_FALSE;
	}
	(*dih)->handle = h;
	tnt_handle_register(h);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "mod_tarantool: new connection to profile '%s' (pool-size %d)\n", pname, h->pool_size);
	return SWITCH_STATUS_SUCCESS;
}

/* Retire an immutable rules snapshot (glob->mutex must be held). The
 * snapshot may still be read by in-flight statements, so it is freed only
 * after a grace period; reloads are rare (manual), so the list is almost
 * always empty. */
static void tnt_rules_snap_retire_locked(tnt_rules_t *old)
{
	int64_t now = switch_micro_time_now() / 1000;
	int i;

	if (!old)
		return;
	/* drop snapshots past the grace period */
	for (i = 0; i < glob->nrules_retired; ) {
		if (now - glob->rules_retired[i].retired_mono >= TNT_RULES_RETIRE_MS) {
			free(glob->rules_retired[i].rules);
			glob->rules_retired[i] = glob->rules_retired[--glob->nrules_retired];
		} else {
			i++;
		}
	}
	if (glob->nrules_retired < TNT_RULES_RETIRED_MAX) {
		glob->rules_retired[glob->nrules_retired].rules = old;
		glob->rules_retired[glob->nrules_retired].retired_mono = now;
		glob->nrules_retired++;
	} else {
		/* list full: reloads are happening faster than the grace period -
		 * leaking one 40 KB snapshot is safer than a use-after-free */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_tarantool: rules retire list full - leaking a snapshot\n");
	}
}

static void tnt_rules_snap_retire(tnt_rules_t *old)
{
	switch_mutex_lock(glob->mutex);
	tnt_rules_snap_retire_locked(old);
	switch_mutex_unlock(glob->mutex);
}

static switch_status_t tnt_handle_destroy(switch_database_interface_handle_t **dih)
{
	tnt_handle_t *h;
	int i;

	if (!dih || !*dih)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)(*dih)->handle;
	if (h) {
		tnt_handle_unregister(h);
		for (i = 0; i < h->pool_size; i++) {
			if (h->conn_locks[i])
				switch_mutex_destroy(h->conn_locks[i]);
			tnt_session_close(&h->sessions[i]);
		}
		if (h->lock)
			switch_mutex_destroy(h->lock);
		/* the snapshot may still be read by an in-flight statement: retire
		 * it through the grace list instead of freeing it right away */
		if (h->rules)
			tnt_rules_snap_retire(h->rules);
		free(h);
	}
	free(*dih);
	*dih = NULL;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t tnt_handle_flush(switch_database_interface_handle_t *dih)
{
	tnt_handle_t *h;

	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;
	/* nothing to flush on a synchronous protocol */
	(void)h;
	return SWITCH_STATUS_SUCCESS;
}

/* True if every statement in the batch is idempotent cleanup DDL
 * (DROP * / CREATE INDEX *). Only such batches may swallow the
 * "Space ... does not exist" error: for data statements (SELECT/DELETE/
 * INSERT/UPDATE) that error MUST reach the core so its reactive schema
 * creation (switch_cache_db_test_reactive) creates the missing table. */
static int tnt_batch_is_cleanup_ddl(const tnt_stmt_t *stmts, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		if (stmts[i].type != TNT_STMT_DROP_TABLE &&
			stmts[i].type != TNT_STMT_CREATE_INDEX) {
			return 0;
		}
	}
	return n > 0;
}

/* Lazy rules refresh: called from the exec path. The rules swap changes
 * the TRANSLATED text of every template, so the per-connection prepared
 * statements (keyed by the translated template hash) are all stale and
 * are dropped under each connection's lock. */
static void tnt_handle_rules_refresh(tnt_handle_t *h)
{
	int i;

	switch_mutex_lock(glob->mutex);
	if (__atomic_load_n(&h->rules_epoch, __ATOMIC_RELAXED) !=
		__atomic_load_n(&glob->rules_epoch, __ATOMIC_ACQUIRE)) {
		tnt_rules_t *nr = (tnt_rules_t *)malloc(sizeof(*nr));

		if (nr) {
			*nr = glob->rules;
			tnt_rules_set_uuid_default(nr, &h->profile);
			tnt_rules_snap_retire_locked(h->rules);
			__atomic_store_n(&h->rules, nr, __ATOMIC_RELEASE);
			__atomic_store_n(&h->rules_epoch, glob->rules_epoch, __ATOMIC_RELAXED);
		}
	}
	switch_mutex_unlock(glob->mutex);
	for (i = 0; i < h->pool_size; i++) {
		if (h->conn_locks[i])
			switch_mutex_lock(h->conn_locks[i]);
		tnt_conn_prep_reset(&h->sessions[i].conn);
		if (h->conn_locks[i])
			switch_mutex_unlock(h->conn_locks[i]);
	}
}

/* FNV-1a 64 over a NUL-terminated string - the translate-cache key
 * (the key is the INPUT TEMPLATE, not the raw text). */
static uint64_t tnt_str_hash(const char *s)
{
	uint64_t hsh = 1469598103934665603ULL;

	while (*s) {
		hsh ^= (uint8_t)*s++;
		hsh *= 1099511628211ULL;
	}
	return hsh;
}

/* Pick the connection for the next statement: the pinned one while a
 * transaction is in progress (ALL statements of the transaction MUST hit
 * the same connection - BEGIN/INSERT/UPDATE/COMMIT on different sessions
 * would silently run the DML outside the transaction and commit an empty
 * one), otherwise round-robin. Short h->lock hold. */
static tnt_session_t *pick_session(tnt_handle_t *h, int *idx)
{
	tnt_session_t *s;

	switch_mutex_lock(h->lock);
	if (h->tx_pinned) {
		/* the transaction owns tx_idx on EVERY pool size: the old code
		 * skipped tx_idx when pool_size > 1, spreading the transaction
		 * statements over other connections (broken transactions) */
		*idx = h->tx_idx;
		s = &h->sessions[h->tx_idx];
	} else {
		*idx = h->rr;
		h->rr = (h->rr + 1) % h->pool_size;
		s = &h->sessions[*idx];
	}
	switch_mutex_unlock(h->lock);
	return s;
}

/* Attempt a prepared-statement execution of a translated TEMPLATE (marker
	* bytes, stage 2). Keyed per connection by the template hash; the bind
	* values come from templateize of THIS call. Falls back to the plain path
	* on every error path, so the caller never loses correctness:
	*   0 = executed via a prepared statement (*res is filled);
	*   1 = fall back (*out receives the rebuilt concrete SQL, or NULL on OOM).
	* Transport failures also return 1: tnt_session_execute restores the
	* session (prep[] dies with the connection via tnt_conn_init/close).
	* The caller holds s's connection lock. */
static int tnt_try_prepared(tnt_handle_t *h, tnt_session_t *s, const char *tpl_tr,
							const tnt_sql_val_t *vals, int nvals,
							tnt_result_t *res, char **out, int *transport)
{
	tnt_conn_t *cn = &s->conn;
	uint64_t phsh = tnt_str_hash(tpl_tr);
	uint8_t *bind = NULL;
	size_t blen = 0;
	char *qsql = NULL;
	uint32_t sid = 0;
	int prc = -1;
	const char *why = NULL;		/* fallback reason (diagnostics) */
	const char *why_detail = NULL;

	*out = NULL;
	if (transport)
		*transport = 0;
	/* prepare_supported comes from the REAL server version in the greeting
	 * (box.prepare appeared in 2.11); prepare_allowed is the per-host
	 * config flag possibly overridden at runtime by 'tarantool prepare' */
	if (cn->fd < 0 || cn->prepare_broken ||
		!cn->prepare_allowed || !cn->prepare_supported) {
		why = cn->fd < 0 ? "no-connection" :
			  cn->prepare_broken ? "prepare-broken" :
			  !cn->prepare_allowed ? "prepare-disabled" :
			  "prepare-unsupported";
		goto fallback;
	}

	/* template -> '?'-parameter SQL (strictly 1:1 byte substitution) */
	qsql = (char *)malloc(strlen(tpl_tr) + 1);
	if (!qsql || tnt_sql_tpl_qmarks(tpl_tr, qsql, strlen(tpl_tr) + 1) < 0) {
		why = "oom:qsql";
		goto fallback;
	}

	if (nvals > 0) {
		size_t bcap = (size_t)nvals * (TNT_SQL_VAL_MAX + 8) + 16;

		bind = (uint8_t *)malloc(bcap);
		if (!bind || tnt_bind_encode(vals, nvals, bind, bcap, &blen) < 0) {
			why = "oom:bind";
			goto fallback;
		}
	}

	if (tnt_conn_prep_lookup(cn, phsh, &sid)) {
		switch_mutex_lock(glob->cache_mutex);
		glob->p_phits++;
		switch_mutex_unlock(glob->cache_mutex);
		prc = tnt_session_exec_prepared(s, sid, bind, blen, res);
	} else {
		prc = tnt_conn_prepare(cn, qsql, &sid);
		if (prc == 0) {
			cn->prep_fail_run = 0;
			switch_mutex_lock(glob->cache_mutex);
			glob->p_prepares++;
			switch_mutex_unlock(glob->cache_mutex);
			tnt_conn_prep_insert(cn, phsh, sid);
			prc = tnt_session_exec_prepared(s, sid, bind, blen, res);
		} else if (prc > 0) {
			/* the server refused to prepare this statement */
			switch_mutex_lock(glob->cache_mutex);
			glob->p_errors++;
			switch_mutex_unlock(glob->cache_mutex);
			why = "prepare-rejected";
			why_detail = cn->error;
			if (++cn->prep_fail_run >= 16) {
				/* old generation / PREPARE unusable on this conn: stop trying */
				cn->prepare_broken = 1;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: PREPARE keeps failing (%s) - disabled for this connection\n",
								  cn->error);
			}
		}
	}

	if (prc == 0) {
		switch_mutex_lock(glob->cache_mutex);
		glob->p_execs++;
		switch_mutex_unlock(glob->cache_mutex);
		free(qsql);
		free(bind);
		return 0;
	}
	if (prc > 0) {
		/* SQL error on EXECUTE (e.g. the prepared statement was
		 * invalidated by a schema change): drop it and surface the error
		 * through the plain path */
		why = "sql-error";
		why_detail = res->error;
		tnt_conn_prep_drop(cn, phsh);
	} else {
		/* transport failure: the connection is dying, its stmt_ids too.
		 * Flag it so the caller does NOT fall back to a plain execute for
		 * a DML statement: the prepared EXECUTE may already have reached
		 * the server, and a retry on a reconnected session would run the
		 * INSERT/UPDATE/DELETE twice. */
		why = "transport";
		if (transport)
			*transport = 1;
		tnt_conn_prep_reset(cn);
	}

fallback:
	switch_mutex_lock(glob->cache_mutex);
	glob->p_fallbacks++;
	switch_mutex_unlock(glob->cache_mutex);
	/* diagnostics under 'tarantool debug on': which statement fell back
		* and why (schema-change invalidation shows as sql-error) */
	if (tnt_debug_active(h->profile_name)) {
		char qb[1024];

		if (tnt_sql_tpl_qmarks(tpl_tr, qb, sizeof(qb)) < 0)
			snprintf(qb, sizeof(qb), "%.*s", (int)sizeof(qb) - 1, tpl_tr);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
						  "mod_tarantool: prepare fallback (%s%s%s): [%s]\n",
						  why ? why : "unknown",
						  why_detail && why_detail[0] ? ": " : "",
						  why_detail && why_detail[0] ? why_detail : "",
						  qb);
	}
	free(qsql);
	free(bind);
	{
		size_t rcap = strlen(tpl_tr) * 2 + 64;

		*out = (char *)malloc(rcap);
		if (!*out || tnt_sql_rebuild(tpl_tr, vals, nvals, *out, rcap) != 0) {
			free(*out);
			*out = NULL;
		}
	}
	return 1;
}

/* Execute a list of already-split statements, each via its own
 * IPROTO_EXECUTE. Tarantool SQL does NOT support multiple statements in a
 * single execute, yet mod_sofia REQUIRES batch support (it probes with
 * "stmt1;stmt2" at startup and refuses to start when the driver rejects
 * the batch), so the driver must run the statements sequentially itself.
 *
 * When callback is non-NULL, every row of every SELECT is delivered to it
 * right after the statement that produced it; otherwise *res keeps only the
 * LAST statement's result (exec_detailed/exec_string contract). */
static switch_status_t tnt_exec_statements(tnt_handle_t *h,
										   const tnt_stmt_t *stmts, int n,
										   switch_core_db_callback_func_t callback, void *pdata,
										   tnt_result_t *res, char **err)
{
	int i, r;
	int any_ran = 0;
	int cleanup_ddl;
	tnt_rules_t *rules;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	memset(res, 0, sizeof(*res));
	cleanup_ddl = tnt_batch_is_cleanup_ddl(stmts, n);

	/* lazy rules refresh: the epoch check is a plain read; the immutable
	 * snapshot swap happens under glob->mutex at most once per handle per
	 * reload. The exec path reads the snapshot WITHOUT any lock, so
	 * statements on different connections translate in parallel. */
	if (glob &&
		__atomic_load_n(&glob->rules_epoch, __ATOMIC_ACQUIRE) !=
			__atomic_load_n(&h->rules_epoch, __ATOMIC_RELAXED))
		tnt_handle_rules_refresh(h);
	rules = glob ? __atomic_load_n(&h->rules, __ATOMIC_ACQUIRE) : NULL;

	/* runtime SQL statistics (accounting BEFORE translation: it measures
	 * the incoming workload, not the rewritten statements). The enabled
	 * flag is read without the lock on purpose - this is a diagnostics
	 * path, and the mutex below keeps mutations vs accounting consistent. */
	if (glob && glob->stats.enabled) {
		switch_mutex_lock(glob->stats_mutex);
		tnt_stats_record(&glob->stats, stmts, n);
		switch_mutex_unlock(glob->stats_mutex);
	}

	for (i = 0; i < n; i++) {
		tnt_session_t *s;
		int sidx;
		char *out = NULL;
		int noop = 0;
		int rc;
		int stmt_retryable;
		tnt_translate_ctx_t ctx;
		char uuidbuf[40];
		/* prepared-statement state (stage 2): lives past the translate
		 * block because the bind values are needed at execute time */
		tnt_sql_val_t *vals = NULL;
		int nvals = 0;
		char *tpl_tr = NULL;	/* translated template with marker bytes */
		int use_prep = 0;
		int tpl_literal = 0;	/* SELECT list carries literals to materialize */

		stmt_retryable = (stmts[i].type == TNT_STMT_SELECT || stmts[i].type == TNT_STMT_BEGIN) ? 1 : 0;

		/* pick the connection (round-robin; the pinned one while a
		 * transaction is in progress) and hold ITS lock for the whole
		 * statement: with pool_size>1 statements on different connections
		 * run in parallel, pool_size=1 reproduces the classic
		 * serialization. All exits from the loop body go through the
		 * stmt_cont/stmt_done labels below to release the lock. */
		s = pick_session(h, &sidx);
		switch_mutex_lock(h->conn_locks[sidx]);

		/* skip-index=true: CREATE INDEX is suppressed except for the names
		 * listed in skip-index-except. A listed UNIQUE index is still NOT
		 * executed: a duplicate key in existing data would abort the core
		 * schema init, so it is reported with a WARNING (full statement
		 * text) and the installer creates it manually after checking. */
		if (h->profile.skip_index && stmts[i].type == TNT_STMT_CREATE_INDEX) {
			char idx_name[TNT_INDEX_NAME_LEN];
			int idx_unique = 0;
			int allow = 0;

			if (tnt_sql_create_index_info(stmts[i].sql, stmts[i].start, stmts[i].end,
										  idx_name, sizeof(idx_name), &idx_unique) == 0) {
				allow = profile_index_allowed(&h->profile, idx_name);
			}
			if (allow && idx_unique) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_tarantool: skipping CREATE UNIQUE INDEX (skip-index-except): "
								  "[%.*s] - create it manually after checking for duplicates\n",
								  (int)(stmts[i].end - stmts[i].start), stmts[i].sql + stmts[i].start);
				goto stmt_cont;
			}
			if (!allow) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
								  "mod_tarantool: skipping CREATE INDEX (skip-index=true): [%.*s]\n",
								  (int)(stmts[i].end - stmts[i].start), stmts[i].sql + stmts[i].start);
				goto stmt_cont;
			}
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "mod_tarantool: creating INDEX (skip-index-except): [%.*s]\n",
							  (int)(stmts[i].end - stmts[i].start), stmts[i].sql + stmts[i].start);
		}

		/* per-statement translation context: fresh core UUIDv7 + global
		 * variable resolver for INSERT injections */
		memset(&ctx, 0, sizeof(ctx));
		if (tnt_uuidv7(uuidbuf) == 0)
			ctx.core_uuid = uuidbuf;
		ctx.resolver = tnt_resolve_global;

		/* translate cache: the key is the INPUT TEMPLATE (data literals
		 * replaced by marker bytes, text lowercased/whitespace-collapsed),
		 * so every shape of the same statement shares one entry. The cache
		 * stores the translated+quoted TEMPLATE; on a hit the caller's own
		 * literals are rebuilt into it. Statements whose rewrite depends on
		 * the literal values (intColumns cast, core-UUID injection,
		 * $${var}) set ctx.ctx_dep and fall back to the raw path. */
		{
			int ver = !strncmp(h->profile.hosts[0].version, "3.", 2) ? 3 : 2;
			uint64_t hsh = 0;
			char *tpl_in = NULL;	/* input template (marker bytes) */
			/* cacheable/preparable statements: DML/SELECT only.
			 * - cache: startup DDL (CREATE/DROP/ALTER, ~70+ one-shot
			 *   shapes) would sit in the cache forever with hits=1 -
			 *   dead ballast that pollutes 'cache show' and hit-rate;
			 * - prepare (stage 2): box.prepare rejects DDL/PRAGMA.
			 * The prepare flag itself is per-HOST (<param name="prepare"/>
			 * in <profile>/<host>, inherited profile -> host), resolved
			 * against the REAL server version from the greeting in
			 * tnt_conn_init/conn_read_greeting. */
			int cacheable = (stmts[i].type == TNT_STMT_SELECT ||
							 stmts[i].type == TNT_STMT_INSERT ||
							 stmts[i].type == TNT_STMT_UPDATE ||
							 stmts[i].type == TNT_STMT_DELETE);
			int prepable = cacheable && s->conn.prepare_allowed;
			const char *words[TNT_RESERVED_MAX];
			int nwords = tnt_reserved_ptr_list(rules, words, TNT_RESERVED_MAX);

			if (glob && cacheable && (glob->tcache.enabled || prepable)) {
				size_t slen = stmts[i].end - stmts[i].start;

				tpl_in = (char *)malloc(slen + 1);
				vals = (tnt_sql_val_t *)malloc(sizeof(tnt_sql_val_t) * TNT_SQL_VALS_MAX);
				if (tpl_in && vals &&
					tnt_sql_templateize(stmts[i].sql, stmts[i].start, stmts[i].end,
										tpl_in, slen + 1, vals, TNT_SQL_VALS_MAX,
										&nvals) == 0) {
					const char *tpl;
					int cnoop = 0;
					int clit = 0;

					/* The template cache is SHARED across profiles, but the
					 * translated/quoted SQL depends on the profile:
					 * full_scan adds SEQSCAN before tcache_store, and the
					 * version branch (2.x vs 3.x) changes some rewrites.
					 * Mix profile name, full_scan and version into the key
					 * so profile A can never reuse profile B's SQL. */
					hsh = tnt_str_hash(tpl_in);
					hsh ^= tnt_str_hash(h->profile_name) + 0x9e3779b97f4a7c15ULL +
						   (hsh << 6) + (hsh >> 2);
					hsh ^= (uint64_t)(h->profile.full_scan ? 1u : 0u);
					hsh ^= (uint64_t)ver << 1;
					switch_mutex_lock(glob->cache_mutex);
					tpl = tnt_tcache_fetch(&glob->tcache, hsh, &cnoop, &clit);
					if (tpl) {
						/* the borrowed template is only valid while we
						 * hold the lock: copy it for the prepared path
						 * (which needs the translated template, not the
						 * rebuilt text) */
						if (prepable) {
							tpl_tr = (char *)malloc(strlen(tpl) + 1);
							if (tpl_tr) {
								memcpy(tpl_tr, tpl, strlen(tpl) + 1);
								noop = cnoop;
								use_prep = 1;
								tpl_literal = clit;
							}
						}
						if (!use_prep) {
							size_t rcap = strlen(tpl) * 2 + 64;

							/* rebuild the concrete statement under the
							 * cache lock */
							out = (char *)malloc(rcap);
							if (out && tnt_sql_rebuild(tpl, vals, nvals, out, rcap) == 0) {
								noop = cnoop;
							} else {
								free(out);
								out = NULL;		/* marker mismatch: treat as miss */
							}
						}
					}
					switch_mutex_unlock(glob->cache_mutex);
				} else {
					/* uncacheable statement (a literal payload over
					 * TNT_SQL_VAL_MAX - e.g. the recovery metadata XML -,
					 * more than TNT_SQL_VALS_MAX literals, a marker byte in
					 * the source) or OOM: tpl_in holds a PARTIAL template
					 * (or garbage) and must NEVER be used as a template
					 * below - drop both buffers and fall through to the
					 * raw translate path, which executes the statement
					 * verbatim. */
					free(tpl_in);
					tpl_in = NULL;
					free(vals);
					vals = NULL;
				}
			}

			if (noop && (out || use_prep)) {
				/* cached no-op */
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
								  "mod_tarantool: skipping statement (no-op): [%.*s]\n",
								  (int)(stmts[i].end - stmts[i].start), stmts[i].sql + stmts[i].start);
				free(out);
				free(tpl_tr);
				free(tpl_in);
				free(vals);
				goto stmt_cont;
			}

			if (!out && !use_prep) {
				/* miss: translate (on the template, raw fallback on any
				 * literal dependency), quote, rebuild, store */
				tnt_stmt_t tst = stmts[i];
				char *pre;

				if (tpl_in) {
					tst.sql = tpl_in;
					tst.start = 0;
					tst.end = strlen(tpl_in);
				}
				pre = tnt_rules_translate(rules, &tst, ver, &ctx, &noop);
				if (pre && tpl_in && ctx.ctx_dep) {
					/* the rewrite depends on the literal values (intColumns
					 * cast etc.): the template result is unusable - go raw */
					free(pre);
					pre = tnt_rules_translate(rules, &stmts[i], ver, &ctx, &noop);
				}
				if (noop) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
									  "mod_tarantool: skipping statement (no-op): [%.*s]\n",
									  (int)(stmts[i].end - stmts[i].start), stmts[i].sql + stmts[i].start);
					free(pre);
					free(tpl_in);
					free(vals);
					goto stmt_cont;
				}
				if (!pre) {
					if (err)
						*err = strdup("mod_tarantool: out of memory translating statement");
					free(tpl_in);
					free(vals);
					status = SWITCH_STATUS_FALSE;
					goto stmt_done;
				}
				/* Quote Tarantool-reserved identifiers; takes ownership of
				 * 'pre'. Every quoted word grows by two chars, so x3+64 is
				 * a safe bound; on overflow (SIZE_MAX) keep the unquoted
				 * translation - never send a TRUNCATED statement. */
				{
					size_t ncap = strlen(pre) * 3 + 64;
					char *nb = (char *)malloc(ncap);

					if (!nb) {
						free(pre);
						free(tpl_in);
						free(vals);
						if (err && *err == NULL)
							*err = strdup("mod_tarantool: out of memory quoting statement");
						status = SWITCH_STATUS_FALSE;
						goto stmt_done;
					}
					if (tnt_sql_quote_reserved(pre, nb, ncap, words, nwords) == (size_t)-1) {
						free(nb);
						nb = pre;	/* overflow: keep the unquoted text */
					} else {
						free(pre);
					}
					out = nb;
					/* full-scan profile: make scans explicit (the fork has
					 * no sql_full_scan session variable, so FROM SEQSCAN t
					 * is the only reliable way to allow a scan) */
					if (h->profile.full_scan) {
						size_t ncap2 = strlen(out) * 2 + 64;
						char *nb2 = (char *)malloc(ncap2);

						if (nb2 && tnt_sql_inject_seqscan(out, nb2, ncap2) == 0) {
							free(out);
							out = nb2;
						} else {
							free(nb2);
						}
					}
				}

				if (tpl_in && !ctx.ctx_dep && prepable) {
					/* store the translated TEMPLATE and execute via a
					 * prepared statement (stage 2). The literal flag is
					 * computed once here: it tells the prepared path that
					 * the SELECT list carries data literals which must be
					 * materialized into constants (Tarantool cannot type
					 * '?' in the SELECT list). */
					int lit = tnt_sql_has_select_markers(out, strlen(out));

					switch_mutex_lock(glob->cache_mutex);
					tnt_tcache_store(&glob->tcache, hsh, out, noop, stmts[i].type, lit);
					switch_mutex_unlock(glob->cache_mutex);
					tpl_tr = out;
					out = NULL;
					use_prep = 1;
					tpl_literal = lit;
				} else if (tpl_in && !ctx.ctx_dep) {
					/* the cache stores the TEMPLATE; rebuild the concrete
					 * text of THIS call for execution. A marker mismatch
					 * means an unexpected rewrite happened - fall back to
					 * the raw translate for correctness and skip storing. */
					size_t rcap = strlen(out) * 2 + 64;
					char *fin = (char *)malloc(rcap);

					if (fin && tnt_sql_rebuild(out, vals, nvals, fin, rcap) == 0) {
						switch_mutex_lock(glob->cache_mutex);
						tnt_tcache_store(&glob->tcache, hsh, out, noop, stmts[i].type, 0);
						switch_mutex_unlock(glob->cache_mutex);
						free(out);
						out = fin;
					} else {
						free(fin);
						free(out);
						out = tnt_rules_translate(rules, &stmts[i], ver, &ctx, &noop);
						if (noop) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
											  "mod_tarantool: skipping statement (no-op): [%.*s]\n",
											  (int)(stmts[i].end - stmts[i].start), stmts[i].sql + stmts[i].start);
							free(out);
							free(tpl_in);
							free(vals);
							goto stmt_cont;
						}
						if (!out) {
							if (err)
								*err = strdup("mod_tarantool: out of memory translating statement");
							free(tpl_in);
							free(vals);
							status = SWITCH_STATUS_FALSE;
							goto stmt_done;
						}
						{
							size_t ncap = strlen(out) * 3 + 64;
							char *nb = (char *)malloc(ncap);

							if (!nb) {
								free(out);
								free(tpl_in);
								free(vals);
								if (err && *err == NULL)
									*err = strdup("mod_tarantool: out of memory quoting statement");
								status = SWITCH_STATUS_FALSE;
								goto stmt_done;
							}
							if (tnt_sql_quote_reserved(out, nb, ncap, words, nwords) == (size_t)-1) {
								free(nb);	/* overflow: keep the unquoted text */
							} else {
								free(out);
								out = nb;
							}
							if (h->profile.full_scan) {
								size_t ncap2 = strlen(out) * 2 + 64;
								char *nb2 = (char *)malloc(ncap2);

								if (nb2 && tnt_sql_inject_seqscan(out, nb2, ncap2) == 0) {
									free(out);
									out = nb2;
								} else {
									free(nb2);
								}
							}
						}
					}
				}
			}
			free(tpl_in);
			/* vals are still needed by the prepared path (bind encoding) */
			if (!use_prep) {
				free(vals);
				vals = NULL;
			}
		}

		/* pool-size>1: several threads share the handle counter */
		__atomic_fetch_add(&h->n_queries, 1, __ATOMIC_RELAXED);
		if (tnt_debug_active(h->profile_name))
			tnt_debug_log(h->profile_name, "out", h->caller_file, h->caller_func, h->caller_line,
						  tpl_tr ? tpl_tr : out);

		/* drop the previous statement's result; *res keeps the LAST one */
		tnt_result_free(res);

		if (use_prep && tpl_tr) {
			/* stage 2: try the prepared-statement path (per-conn stmt_id
			 * cache + bind); on any error it falls back and *out receives
			 * the rebuilt concrete SQL for the plain path */
			char *fb = NULL;

			if (tpl_literal) {
				/* the SELECT list carries data literals: materialize them
				 * into constants (Tarantool cannot type '?' there) and drop
				 * their values from the bind array. The result is a
				 * partially materialized template: constants in SELECT,
				 * marker bytes in WHERE. */
				size_t mcap = strlen(tpl_tr) * 2 + 64;
				char *mt = (char *)malloc(mcap);

				if (mt && tnt_sql_materialize_select(tpl_tr, vals, &nvals, mt, mcap) == 0) {
					free(tpl_tr);
					tpl_tr = mt;
				} else {
					free(mt);
					/* cannot materialize (OOM): fall back to the plain path */
					use_prep = 0;
				}
			}

			if (use_prep) {
				int prep_transport = 0;

				rc = tnt_try_prepared(h, s, tpl_tr, vals, nvals, res, &fb,
									  &prep_transport);
				free(tpl_tr);
				tpl_tr = NULL;
				free(vals);
				vals = NULL;
				if (rc == 0) {
					h->affected_rows = res->affected_rows >= 0 ? res->affected_rows : 0;
					if (callback && res->ncols > 0) {
						for (r = 0; r < res->nrows; r++) {
							if (callback(pdata, res->ncols, res->rows[r], res->col_name))
								break;
						}
					}
					any_ran = 1;
					goto stmt_cont;
				}
				if (!fb) {
					if (err && *err == NULL)
						*err = strdup("mod_tarantool: out of memory rebuilding statement");
					status = SWITCH_STATUS_FALSE;
					goto stmt_done;
				}
				if (prep_transport &&
					(stmts[i].type == TNT_STMT_INSERT ||
					 stmts[i].type == TNT_STMT_UPDATE ||
					 stmts[i].type == TNT_STMT_DELETE)) {
					/* The prepared EXECUTE was sent but the reply was lost.
					 * Re-running the DML on a reconnected session could apply
					 * it twice - surface the transport error instead. */
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "mod_tarantool: DML not retried after transport failure "
									  "(possible in-flight duplicate avoided)\n");
					if (err && *err == NULL)
						*err = strdup(res->error[0] ? res->error : "transport failure during prepared DML");
					free(fb);
					status = SWITCH_STATUS_FALSE;
					goto stmt_done;
				}
				out = fb;	/* fall through to the plain execute below */
			} else {
				/* materialization failed: rebuild the concrete SQL from the
				 * original template and run the plain path */
				size_t rcap = strlen(tpl_tr) * 2 + 64;

				out = (char *)malloc(rcap);
				if (!out || tnt_sql_rebuild(tpl_tr, vals, nvals, out, rcap) != 0) {
					free(out);
					out = NULL;
					if (err && *err == NULL)
						*err = strdup("mod_tarantool: out of memory rebuilding statement");
					status = SWITCH_STATUS_FALSE;
					goto stmt_done;
				}
				free(tpl_tr);
				tpl_tr = NULL;
				free(vals);
				vals = NULL;
			}
		}

		rc = tnt_session_execute(s, out, stmt_retryable, res);
		if (rc == 1) {
			/* deterministic SQL error: report unless benign */
			if (cleanup_ddl && tnt_rules_is_benign_error(res->error, 1)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
								  "mod_tarantool: benign error treated as success: [%s]\n", res->error);
				free(out);
				any_ran = 1;
				goto stmt_cont;
			}
			/* surface the rejected SQL under 'tarantool debug on' — the core
			 * (test_reactive) often hides the CREATE failure, leaving a
			 * silent init loop */
			if (tnt_debug_active(h->profile_name)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
								  "mod_tarantool: SQL rejected [%s]: %s\n", out, res->error);
			}
			if (err && *err == NULL)
				*err = strdup(res->error[0] ? res->error : "tarantool SQL error");
			free(out);
			status = SWITCH_STATUS_FALSE;
			goto stmt_done;
		} else if (rc < 0) {
			if (err && *err == NULL)
				*err = strdup(tnt_conn_last_error(&s->conn));
			free(out);
			status = SWITCH_STATUS_FALSE;
			goto stmt_done;
		} else {
			h->affected_rows = res->affected_rows >= 0 ? res->affected_rows : 0;
			if (callback && res->ncols > 0) {
				for (r = 0; r < res->nrows; r++) {
					if (callback(pdata, res->ncols, res->rows[r], res->col_name))
						break;
				}
			}
		}
		any_ran = 1;
		free(out);
		switch_mutex_unlock(h->conn_locks[sidx]);
		continue;

	stmt_cont:
		switch_mutex_unlock(h->conn_locks[sidx]);
		continue;

	stmt_done:
		switch_mutex_unlock(h->conn_locks[sidx]);
		goto done;
	}

	if (!any_ran)
		status = SWITCH_STATUS_SUCCESS;

done:
	return status;
}

/* Execute a full SQL string (which may contain several statements).
 * Splits it, runs every statement with its own IPROTO_EXECUTE (Tarantool
 * has no multi-statement execute), and fills *res with the LAST result. */
static switch_status_t tnt_exec_sql(tnt_handle_t *h, const char *sql,
									tnt_result_t *res, char **err)
{
	tnt_stmt_t stmts[TNT_SQL_MAX_STMTS];
	int n;
	switch_status_t st;

	memset(res, 0, sizeof(*res));

	if (zstr(sql))
		return SWITCH_STATUS_SUCCESS;

	if (tnt_debug_active(h->profile_name))
		tnt_debug_log(h->profile_name, "in", h->caller_file, h->caller_func, h->caller_line, sql);

	n = tnt_sql_split(sql, stmts, TNT_SQL_MAX_STMTS);
	st = tnt_exec_statements(h, stmts, n, NULL, NULL, res, err);
	return st;
}

static switch_status_t tnt_exec_detailed(const char *file, const char *func, int line,
										 switch_database_interface_handle_t *dih,
										 const char *sql, char **err)
{
	tnt_handle_t *h;
	tnt_result_t res;
	switch_status_t st;

	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;

	/* remember the first callsite that uses this connection (short
	 * h->lock hold: parallel callers race only on the very first call) */
	if (!h->caller_set) {
		switch_mutex_lock(h->lock);
		if (!h->caller_set) {
			snprintf(h->caller_file, sizeof(h->caller_file), "%s", file ? file : "?");
			snprintf(h->caller_func, sizeof(h->caller_func), "%s", func ? func : "?");
			h->caller_line = line;
			h->caller_set = 1;
		}
		switch_mutex_unlock(h->lock);
	}

	st = tnt_exec_sql(h, sql, &res, err);
	tnt_result_free(&res);
	return st;
}

static switch_status_t tnt_exec_string(switch_database_interface_handle_t *dih,
									   const char *sql, char *resbuf, size_t len, char **err)
{
	tnt_handle_t *h;
	tnt_result_t res;
	switch_status_t st;

	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;

	/* exec_string has no file/func/line; label the caller explicitly */
	if (!h->caller_set) {
		switch_mutex_lock(h->lock);
		if (!h->caller_set) {
			snprintf(h->caller_file, sizeof(h->caller_file), "%s", "exec_string");
			snprintf(h->caller_func, sizeof(h->caller_func), "%s", "exec_string");
			h->caller_line = 0;
			h->caller_set = 1;
		}
		switch_mutex_unlock(h->lock);
	}

	st = tnt_exec_sql(h, sql, &res, err);
	if (st == SWITCH_STATUS_SUCCESS && res.nrows > 0 && res.ncols > 0 && resbuf && len > 0) {
		snprintf(resbuf, len, "%s", res.rows[0][0] ? res.rows[0][0] : "");
	}
	tnt_result_free(&res);
	return st;
}

static switch_status_t tnt_set_auto_commit(switch_database_interface_handle_t *dih, switch_bool_t on)
{
	tnt_handle_t *h;

	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;
	if (!on) {
		/* transaction start: pin the current round-robin connection so
		 * every statement of the transaction hits the SAME connection
		 * (other callers skip the pinned one when pool_size > 1) */
		switch_mutex_lock(h->lock);
		if (!h->tx_pinned) {
			h->tx_idx = h->rr;
			h->rr = (h->rr + 1) % h->pool_size;
			h->tx_pinned = 1;
		}
		switch_mutex_unlock(h->lock);
	} else {
		switch_mutex_lock(h->lock);
		h->tx_pinned = 0;
		switch_mutex_unlock(h->lock);
	}
	h->auto_commit = on;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t tnt_commit(switch_database_interface_handle_t *dih)
{
	tnt_handle_t *h;

	(void)dih;
	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;
	switch_mutex_lock(h->lock);
	h->tx_pinned = 0;
	switch_mutex_unlock(h->lock);
	h->auto_commit = SWITCH_TRUE;
	/* Tarantool is always in autocommit mode for single statements */
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t tnt_rollback(switch_database_interface_handle_t *dih)
{
	tnt_handle_t *h;

	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;
	switch_mutex_lock(h->lock);
	h->tx_pinned = 0;
	switch_mutex_unlock(h->lock);
	h->auto_commit = SWITCH_TRUE;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t tnt_affected_rows(switch_database_interface_handle_t *dih, int *affected_rows)
{
	tnt_handle_t *h;

	if (!dih || !dih->handle || !affected_rows)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;
	*affected_rows = h->affected_rows;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t tnt_callback_exec_detailed(const char *file, const char *func, int line,
												  switch_database_interface_handle_t *dih,
												  const char *sql,
												  switch_core_db_callback_func_t callback,
												  void *pdata, char **err)
{
	tnt_handle_t *h;
	tnt_result_t res;
	tnt_stmt_t stmts[TNT_SQL_MAX_STMTS];
	int n;
	switch_status_t st;

	if (!dih || !dih->handle)
		return SWITCH_STATUS_FALSE;
	h = (tnt_handle_t *)dih->handle;
	switch_assert(callback != NULL);

	/* remember the first callsite that uses this connection (short
	 * h->lock hold: parallel callers race only on the very first call) */
	if (!h->caller_set) {
		switch_mutex_lock(h->lock);
		if (!h->caller_set) {
			snprintf(h->caller_file, sizeof(h->caller_file), "%s", file ? file : "?");
			snprintf(h->caller_func, sizeof(h->caller_func), "%s", func ? func : "?");
			h->caller_line = line;
			h->caller_set = 1;
		}
		switch_mutex_unlock(h->lock);
	}

	if (tnt_debug_active(h->profile_name))
		tnt_debug_log(h->profile_name, "in", h->caller_file, h->caller_func, h->caller_line, sql);

	/* batch = several ';'-separated statements: deliver every row of every
	 * SELECT to the callback (tnt_exec_statements does it inline) */
	n = tnt_sql_split(sql, stmts, TNT_SQL_MAX_STMTS);
	st = tnt_exec_statements(h, stmts, n, callback, pdata, &res, err);
	tnt_result_free(&res);
	return st;
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

#define SWITCH_DATABASE_API_SYNTAX "tarantool [<command> [args]]\n"

static void api_print_profile(switch_stream_handle_t *stream, const tnt_profile_cfg_t *p, int detail)
{
	int i;

	stream->write_function(stream, "Profile: %s\n", p->name);
	stream->write_function(stream, "  hosts: %d, pool-size: %d, user: %s, skip-index: %s, full-scan: %s\n",
						   p->nhosts, p->pool_size, p->username, p->skip_index ? "true" : "false",
						   p->full_scan ? "true" : "false");
	if (p->nindex_except > 0) {
		stream->write_function(stream, "  skip-index-except: %d [", p->nindex_except);
		for (i = 0; i < p->nindex_except; i++)
			stream->write_function(stream, "%s%s", i ? ", " : "", p->index_except[i]);
		stream->write_function(stream, "]\n");
	}
	if (p->init_sql[0])
		stream->write_function(stream, "  init-sql: %s\n", p->init_sql);
	for (i = 0; i < p->nhosts; i++) {
		const tnt_host_cfg_t *h = &p->hosts[i];

		stream->write_function(stream, "  host[%d]: %s%s%s:%u v%s\n", i,
							   h->use_unix ? "unix:" : "", h->addr,
							   h->use_unix ? "" : ":",
							   h->port, h->version[0] ? h->version : "?");
	}
	(void)detail;
}

/* CLOCK_MONOTONIC milliseconds since boot (the same clock tnt_client.c uses
 * to timestamp conn.last_used_mono). switch_micro_time_now() is wall-clock
 * (epoch), so subtracting it from a monotonic timestamp yields garbage. */
static int64_t tnt_mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Format a duration (seconds) as days:hours:minutes:seconds with units
	* appearing progressively: "1d 02:03:04", "02:03:04", "03:04", "4s". */
static void tnt_fmt_age(int64_t sec, char *buf, size_t cap)
{
	int64_t d, h, m, s;

	if (sec < 0)
		sec = 0;
	d = sec / 86400;
	sec %= 86400;
	h = sec / 3600;
	sec %= 3600;
	m = sec / 60;
	s = sec % 60;

	if (d > 0)
		snprintf(buf, cap, "%" PRId64 "d %02" PRId64 ":%02" PRId64 ":%02" PRId64, d, h, m, s);
	else if (h > 0)
		snprintf(buf, cap, "%02" PRId64 ":%02" PRId64 ":%02" PRId64, h, m, s);
	else if (m > 0)
		snprintf(buf, cap, "%02" PRId64 ":%02" PRId64, m, s);
	else
		snprintf(buf, cap, "%" PRId64 "s", s);
}

/* Return the command tail after the first nwords whitespace-separated
 * words, or NULL when the command has fewer words. The tail is a pointer
 * into cmd (the caller copies it if needed). Used by the sql/translate
 * subcommands: rejoining strtok'd argv is capped at 15 tokens and loses
 * quotes/spaces, which truncates long statements (e.g. JOIN subqueries). */
static const char *api_cmd_tail(const char *cmd, int nwords)
{
	const char *p = cmd;
	int i;

	if (!cmd)
		return NULL;
	for (i = 0; i < nwords; i++) {
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p)
			return NULL;
		while (*p && !isspace((unsigned char)*p))
			p++;
	}
	while (*p && isspace((unsigned char)*p))
		p++;
	return *p ? p : NULL;
}

/* Copy the first whitespace-separated word of s into buf (cap bytes incl.
 * NUL). Returns buf on success, NULL when s is empty/whitespace-only. */
static const char *api_first_word(const char *s, char *buf, size_t cap)
{
	size_t n = 0;

	if (!s || cap == 0)
		return NULL;
	while (*s && isspace((unsigned char)*s))
		s++;
	while (*s && !isspace((unsigned char)*s) && n + 1 < cap)
		buf[n++] = *s++;
	buf[n] = '\0';
	return n ? buf : NULL;
}

/* Resolve ${...} maintenance variables and validate SQL syntax for the
 * sql/translate API commands. Variable resolution uses tnt_maint_expand
 * with sample-time (the same set as <maintenance>: ${now}, ${epoch},
 * ${hostname}, ${switchname}, ${strftime(<fmt>)}); an unknown variable
 * aborts with "unknown maintenance variable '<name>'" in *reason. The
 * resolved text is then checked by tnt_sql_validate (want_select=0: any
 * DML/DDL is accepted, not only SELECT). Returns 0 on success with the
 * resolved query in *resolved (rescap bytes incl. NUL); -1 on error with
 * a human-readable cause in *reason (reason_cap bytes incl. NUL). */
static int api_resolve_validate(const char *query, char *resolved, size_t rescap,
								char *reason, size_t reason_cap)
{
	char badvar[128];

	if (!query || !resolved || !reason || !reason_cap)
		return -1;

	badvar[0] = '\0';
	reason[0] = '\0';

	/* resolve variables: ${now}/${epoch}/${hostname}/${switchname}/${strftime(...)} */
	if (tnt_maint_expand(query, resolved, rescap, switch_epoch_time_now(NULL),
						 badvar, sizeof(badvar)) != 0) {
		if (badvar[0])
			snprintf(reason, reason_cap, "unknown maintenance variable '%s'", badvar);
		else
			snprintf(reason, reason_cap, "query too long or expansion failed");
		return -1;
	}

	/* validate syntax: want_select=0 (accept any DML/DDL, not just SELECT) */
	if (tnt_sql_validate(resolved, 0, reason, reason_cap) != 0) {
		return -1;
	}

	return 0;
}

SWITCH_STANDARD_API(api_tarantool)
{
	char *mycopy = NULL;
	char *argv[16] = { 0 };
	int argc = 0;
	char *p;
	const char *sub = "";
	const char *args = cmd;

	(void)session;

	if (!zstr(args)) {
		mycopy = strdup(args);
		p = strtok(mycopy, " \t\r\n");
		while (p && argc < 15) {
			argv[argc++] = p;
			p = strtok(NULL, " \t\r\n");
		}
	}
	if (argc > 0)
		sub = argv[0];

	if (!strcasecmp(sub, "help") || !strcasecmp(sub, "")) {
		stream->write_function(stream, "Usage: %s\n", SWITCH_DATABASE_API_SYNTAX);
		stream->write_function(stream, "  status            - connection/profile status\n");
		stream->write_function(stream, "  list              - list configured profiles\n");
		stream->write_function(stream, "  stats             - counters\n");
		stream->write_function(stream, "  debug on|off [profile] - enable/disable SQL tracing\n");
		stream->write_function(stream, "  conns [profile]   - list active connections (and their callers)\n");
		stream->write_function(stream, "  ping <profile>    - ping the pool (first reachable host)\n");
		stream->write_function(stream, "  check <profile>   - ping every host in the profile\n");
		stream->write_function(stream, "  sql <profile> <q> - run a raw query\n");
		stream->write_function(stream, "  translate <q>     - show translated SQL\n");
		stream->write_function(stream, "  sqlstats on|off|reset | tables [<t1> ...|all] | show [N] [table]\n");
		stream->write_function(stream, "                    - runtime SQL template statistics\n");
		stream->write_function(stream, "  cache on|off|reset | show [N] [full]\n");
		stream->write_function(stream, "                    - statement translate cache control\n");
		stream->write_function(stream, "  prepare on|off|reset|show\n");
		stream->write_function(stream, "                    - statement prepared control\n");
		stream->write_function(stream, "  cb show|reset     - shared circuit breaker state/counters\n");
		stream->write_function(stream, "  maintenance show|restart - <maintenance> scheduler state / immediate tick\n");
		stream->write_function(stream, "  reload            - reload tarantool.conf.xml\n");
		stream->write_function(stream, "  drop              - release resources (no-op in v1)\n");
		stream->write_function(stream, "  version           - module version\n");
	} else if (!strcasecmp(sub, "list")) {
		int i;

		switch_mutex_lock(glob->mutex);
		for (i = 0; i < glob->nprofiles; i++)
			api_print_profile(stream, &glob->profiles[i], 0);
		switch_mutex_unlock(glob->mutex);
	} else if (!strcasecmp(sub, "status")) {
		switch_mutex_lock(glob->mutex);
		if (glob->nprofiles == 0) {
			stream->write_function(stream, "no profiles configured\n");
		} else {
			int i;

			for (i = 0; i < glob->nprofiles; i++)
				api_print_profile(stream, &glob->profiles[i], 1);
		}
		switch_mutex_unlock(glob->mutex);
	} else if (!strcasecmp(sub, "stats")) {
		stream->write_function(stream, "mod_tarantool stats: profiles=%d\n", glob->nprofiles);
	} else if (!strcasecmp(sub, "reload")) {
		switch_status_t st = config_load();

		if (st == SWITCH_STATUS_SUCCESS) {
			stream->write_function(stream, "reload ok\n");
			tnt_event_emit("config-reload", "", "ok");
		} else if (tnt_cfg_view_fatal) {
			/* oversized <views> body: keep the previously applied config
			 * (the CRIT detail was already printed while parsing) */
			stream->write_function(stream,
								   "reload failed: <views> body exceeds %d bytes; "
								   "old config kept, fix tarantool.conf.xml and reload again\n",
								   TNT_VIEW_BODY_LEN);
			tnt_event_emit("config-reload", "", "view-too-large");
		} else {
			stream->write_function(stream, "reload failed (see console log)\n");
			tnt_event_emit("config-reload", "", "failed");
		}
	} else if (!strcasecmp(sub, "version")) {
		stream->write_function(stream, "mod_tarantool %s\n", TNT_VERSION);
	} else if (!strcasecmp(sub, "drop")) {
		stream->write_function(stream, "drop: no-op in v1\n");
	} else if (!strcasecmp(sub, "sqlstats")) {
		const char *what = argc > 1 ? argv[1] : NULL;

		if (!what || !strcasecmp(what, "show")) {
			/* tarantool sqlstats show [N] [table] */
			int topn = 0;
			const char *only = NULL;
			char *buf;

			if (argc > 2)
				topn = atoi(argv[2]);
			if (argc > 3)
				only = argv[3];
			buf = (char *)malloc(65536);
			if (!buf) {
				stream->write_function(stream, "sqlstats: out of memory\n");
				return SWITCH_STATUS_SUCCESS;
			}
			/* snapshot under the lock, format/sort OUTSIDE it (the hot path
			 * takes stats_mutex per statement) */
			{
				tnt_stats_t *snap = (tnt_stats_t *)malloc(sizeof(*snap));

				if (snap) {
					switch_mutex_lock(glob->stats_mutex);
					*snap = glob->stats;
					switch_mutex_unlock(glob->stats_mutex);
					tnt_stats_show(snap, topn, only, buf, 65536);
					free(snap);
				} else {
					switch_mutex_lock(glob->stats_mutex);
					tnt_stats_show(&glob->stats, topn, only, buf, 65536);
					switch_mutex_unlock(glob->stats_mutex);
				}
			}
			stream->write_function(stream, "%s", buf);
			free(buf);
		} else if (!strcasecmp(what, "on") || !strcasecmp(what, "off")) {
			int on = !strcasecmp(what, "on");

			switch_mutex_lock(glob->stats_mutex);
			glob->stats.enabled = on;
			switch_mutex_unlock(glob->stats_mutex);
			stream->write_function(stream, "sqlstats: %s\n", on ? "on" : "off");
		} else if (!strcasecmp(what, "reset")) {
			/* counters cleared AND filter restored to "all"; the on/off
			 * state is intentionally preserved */
			switch_mutex_lock(glob->stats_mutex);
			tnt_stats_reset(&glob->stats);
			switch_mutex_unlock(glob->stats_mutex);
			stream->write_function(stream, "sqlstats: counters cleared, filter=all\n");
		} else if (!strcasecmp(what, "tables")) {
			/* tarantool sqlstats tables            -> show current filter
			 * tarantool sqlstats tables all        -> filter = all
			 * tarantool sqlstats tables t1 [t2...] -> REPLACE the filter */
			if (argc == 2) {
				switch_mutex_lock(glob->stats_mutex);
				if (glob->stats.ntables < 0) {
					stream->write_function(stream, "sqlstats: filter=all\n");
				} else {
					int k;

					stream->write_function(stream, "sqlstats: filter (%d):",
										   glob->stats.ntables);
					for (k = 0; k < glob->stats.ntables; k++)
						stream->write_function(stream, " %s", glob->stats.tables[k]);
					stream->write_function(stream, "\n");
				}
				switch_mutex_unlock(glob->stats_mutex);
			} else if (argc == 3 && !strcasecmp(argv[2], "all")) {
				switch_mutex_lock(glob->stats_mutex);
				tnt_stats_tables_set(&glob->stats, NULL, 0);
				switch_mutex_unlock(glob->stats_mutex);
				stream->write_function(stream, "sqlstats: filter=all\n");
			} else {
				/* foolproofing: replace semantics, lower-case, silent dedup,
				 * cap 32; echo the applied list so the operator sees exactly
				 * what is in effect */
				int applied;

				switch_mutex_lock(glob->stats_mutex);
				applied = tnt_stats_tables_set(&glob->stats,
											   (const char *const *)&argv[2],
											   argc - 2);
				stream->write_function(stream, "sqlstats: filter set (%d):",
									   applied);
				if (glob->stats.ntables <= 0) {
					stream->write_function(stream, " all");
				} else {
					int k;

					for (k = 0; k < glob->stats.ntables; k++)
						stream->write_function(stream, " %s", glob->stats.tables[k]);
				}
				switch_mutex_unlock(glob->stats_mutex);
				stream->write_function(stream, "\n");
				if (applied < argc - 2)
					stream->write_function(stream,
										   "sqlstats: WARNING input had %d names, filter limited to %d\n",
										   argc - 2, applied);
			}
		} else {
			stream->write_function(stream,
								   "Usage: tarantool sqlstats on|off|reset|tables|show\n");
		}
	} else if (!strcasecmp(sub, "cache")) {
		const char *what = argc > 1 ? argv[1] : NULL;

		if (!what || !strcasecmp(what, "show")) {
			/* tarantool cache show [N] [full] */
			int topn = 0, full = 0;
			char *buf;

			if (argc > 2)
				topn = atoi(argv[2]);
			if (argc > 3 && !strcasecmp(argv[3], "full"))
				full = 1;
			buf = (char *)malloc(65536);
			if (!buf) {
				stream->write_function(stream, "cache: out of memory\n");
				return SWITCH_STATUS_SUCCESS;
			}
			/* take a snapshot under the lock, format/sort OUTSIDE it: the
			 * hot path takes cache_mutex on every statement, so holding it
			 * through the 64 KB formatting would stall all worker threads */
			{
				tnt_tcache_t *snap = (tnt_tcache_t *)malloc(sizeof(*snap));

				if (snap) {
					switch_mutex_lock(glob->cache_mutex);
					*snap = glob->tcache;
					switch_mutex_unlock(glob->cache_mutex);
					tnt_tcache_show(snap, topn, full, buf, 65536);
					free(snap);
				} else {
					switch_mutex_lock(glob->cache_mutex);
					tnt_tcache_show(&glob->tcache, topn, full, buf, 65536);
					switch_mutex_unlock(glob->cache_mutex);
				}
			}
			stream->write_function(stream, "%s", buf);
			free(buf);
		} else if (!strcasecmp(what, "on") || !strcasecmp(what, "off")) {
			int on = !strcasecmp(what, "on");

			switch_mutex_lock(glob->cache_mutex);
			glob->tcache.enabled = on;
			if (!on)
				tnt_tcache_invalidate(&glob->tcache);
			switch_mutex_unlock(glob->cache_mutex);
			stream->write_function(stream, "cache: %s%s\n", on ? "on" : "off",
								   on ? "" : " (entries invalidated)");
		} else if (!strcasecmp(what, "reset")) {
			switch_mutex_lock(glob->cache_mutex);
			tnt_tcache_reset(&glob->tcache);
			switch_mutex_unlock(glob->cache_mutex);
			stream->write_function(stream, "cache: cleared, counters reset\n");
		} else {
			stream->write_function(stream,
								   "Usage: tarantool cache on|off|reset|show [N] [full]\n");
		}
	} else if (!strcasecmp(sub, "cb")) {
		const char *what = argc > 1 ? argv[1] : NULL;

		if (!what || !strcasecmp(what, "show")) {
			/* tarantool cb show */
			char *buf = (char *)malloc(16384);

			if (!buf) {
				stream->write_function(stream, "cb: out of memory\n");
				return SWITCH_STATUS_SUCCESS;
			}
			tnt_cb_show(buf, 16384);
			stream->write_function(stream, "%s", buf);
			free(buf);
		} else if (!strcasecmp(what, "reset")) {
			tnt_cb_reset_all();
			stream->write_function(stream, "cb: all breakers reset to closed\n");
		} else {
			stream->write_function(stream, "Usage: tarantool cb show|reset\n");
		}
	} else if (!strcasecmp(sub, "maintenance")) {
		const char *what = argc > 1 ? argv[1] : NULL;

		if (!what || !strcasecmp(what, "show")) {
			int i;
			char agebuf[32];

			switch_mutex_lock(glob->mutex);
			tnt_fmt_age(glob->maint_last_run_mono ?
				(switch_micro_time_now() / 1000 - glob->maint_last_run_mono) / 1000 : -1,
				agebuf, sizeof(agebuf));
			stream->write_function(stream,
				"maintenance: %s, interval=%ds, entries=%d, runs=%llu, last run %s ago\n",
				glob->maint_enabled ? "enabled" : "disabled",
				glob->maint_interval, glob->nmaint_sql,
				(unsigned long long)glob->maint_runs,
				glob->maint_last_run_mono ? agebuf : "never");
			for (i = 0; i < glob->nmaint_sql; i++)
				stream->write_function(stream, "  [%d] profile=%s\n    sql: %.1024s\n",
					i, glob->maint_sql[i].profile, glob->maint_sql[i].sql);
			switch_mutex_unlock(glob->mutex);
		} else if (!strcasecmp(what, "restart")) {
			__atomic_store_n(&maint_wakeup, 1, __ATOMIC_RELEASE);
			/* respawn the thread if it died or was never started */
			if (!maint_thread) {
				maint_thread_running = 1;
				switch_thread_create(&maint_thread, NULL, tnt_maint_run, NULL, glob->pool);
			}
			stream->write_function(stream, "maintenance: wakeup signaled\n");
		} else {
			stream->write_function(stream, "Usage: tarantool maintenance show|restart\n");
		}
	} else if (!strcasecmp(sub, "prepare")) {
		const char *what = argc > 1 ? argv[1] : NULL;

		if (!what || !strcasecmp(what, "show")) {
			/* tarantool prepare show */
			int k;

			/* per-profile config (static snapshot) */
			switch_mutex_lock(glob->mutex);
			for (k = 0; k < glob->nprofiles; k++) {
				int hi;
				int on_hosts = 0;

				for (hi = 0; hi < glob->profiles[k].nhosts; hi++)
					on_hosts += glob->profiles[k].hosts[hi].prepare > 0;
				stream->write_function(stream, "profile '%s': prepare on %d/%d host(s)\n",
									   glob->profiles[k].name, on_hosts,
									   glob->profiles[k].nhosts);
			}
			switch_mutex_unlock(glob->mutex);

			/* live connections (config + runtime overrides), one line per
			 * pool connection. Format into a heap buffer while holding the
			 * locks, emit AFTER unlocking: write_function() may block on a
			 * slow CLI client and must not stall handle_new/reload. */
			{
				char *obuf = (char *)malloc(65536);
				size_t oo = 0;

				if (!obuf) {
					stream->write_function(stream, "prepare: out of memory\n");
					return SWITCH_STATUS_SUCCESS;
				}
				switch_mutex_lock(glob->mutex);
				for (k = 0; k < glob->nhandles && oo + 256 < 65536; k++) {
					tnt_handle_t *hh = glob->handles[k];
					int si;

					if (!hh)
						continue;
					for (si = 0; si < hh->pool_size && oo + 256 < 65536; si++) {
						tnt_session_t *ss = &hh->sessions[si];
						int allowed, maj, min, sup;

						if (hh->conn_locks[si])
							switch_mutex_lock(hh->conn_locks[si]);
						allowed = ss->conn.prepare_allowed;
						maj = ss->conn.server_major;
						min = ss->conn.server_minor;
						sup = ss->conn.prepare_supported;
						if (hh->conn_locks[si])
							switch_mutex_unlock(hh->conn_locks[si]);
						oo += (size_t)snprintf(obuf + oo, 65536 - oo,
											   "conn '%s'[%d/%d]: prepare %s, server %d.%d, %s\n",
											   hh->profile_name, si, hh->pool_size,
											   allowed ? "allowed" : "off", maj, min,
											   sup ? "PREPARE ok" : "PREPARE unsupported (<2.11)");
					}
				}
				switch_mutex_unlock(glob->mutex);
				stream->write_function(stream, "%s", obuf);
				free(obuf);
			}

			switch_mutex_lock(glob->cache_mutex);
			{
				uint64_t lookups = glob->p_phits + glob->p_prepares;
				double hr = lookups ? (100.0 * (double)glob->p_phits / (double)lookups) : 0.0;

				stream->write_function(stream,
									   "prepares: %llu  execs: %llu  prep-cache hits: %llu (%.2f%%)  fallbacks: %llu  errors: %llu\n",
									   (unsigned long long)glob->p_prepares,
									   (unsigned long long)glob->p_execs,
									   (unsigned long long)glob->p_phits, hr,
									   (unsigned long long)glob->p_fallbacks,
									   (unsigned long long)glob->p_errors);
			}
			switch_mutex_unlock(glob->cache_mutex);
		} else if (!strcasecmp(what, "on") || !strcasecmp(what, "off")) {
			/* runtime override: applied to every LIVE connection; reverts
			 * to the host config on reconnect (tnt_conn_init) */
			int on = !strcasecmp(what, "on");
			int k, n = 0;

			switch_mutex_lock(glob->mutex);
			for (k = 0; k < glob->nhandles; k++) {
				tnt_handle_t *hh = glob->handles[k];
				int si;

				if (!hh)
					continue;
				for (si = 0; si < hh->pool_size; si++) {
					if (hh->conn_locks[si])
						switch_mutex_lock(hh->conn_locks[si]);
					hh->sessions[si].conn.prepare_allowed = on;
					n++;
					if (hh->conn_locks[si])
						switch_mutex_unlock(hh->conn_locks[si]);
				}
			}
			switch_mutex_unlock(glob->mutex);
			stream->write_function(stream,
								   "prepare: %s for %d live connection(s) (reverts to config on reconnect)\n",
								   on ? "on" : "off", n);
		} else if (!strcasecmp(what, "reset")) {
			switch_mutex_lock(glob->cache_mutex);
			glob->p_prepares = 0;
			glob->p_execs = 0;
			glob->p_phits = 0;
			glob->p_fallbacks = 0;
			glob->p_errors = 0;
			switch_mutex_unlock(glob->cache_mutex);
			stream->write_function(stream, "prepare: counters reset\n");
		} else {
			stream->write_function(stream, "Usage: tarantool prepare on|off|reset|show\n");
		}
	} else if (!strcasecmp(sub, "debug")) {
		const char *what = argc > 1 ? argv[1] : NULL;
		const char *pname = argc > 2 ? argv[2] : NULL;

		if (!what || (strcasecmp(what, "on") && strcasecmp(what, "off"))) {
			stream->write_function(stream, "usage: tarantool debug on|off [profile]\n");
			goto out;
		}
		switch_mutex_lock(glob->mutex);
		__atomic_store_n(&glob->debug, !strcasecmp(what, "on") ? 1 : 0, __ATOMIC_RELEASE);
		if (pname)
			snprintf(glob->debug_profile, sizeof(glob->debug_profile), "%s", pname);
		else
			glob->debug_profile[0] = '\0';
		switch_mutex_unlock(glob->mutex);
		stream->write_function(stream, "debug %s%s%s\n", what,
							   pname ? " (profile: " : "", pname ? pname : "");
		if (pname)
			stream->write_function(stream, ")\n");
		tnt_event_emit(!strcasecmp(what, "on") ? "debug-on" : "debug-off",
					   pname ? pname : "", "");
	} else if (!strcasecmp(sub, "conns")) {
		const char *pname = argc > 1 ? argv[1] : NULL;
		int i, shown = 0, up = 0;
		char *obuf = (char *)malloc(65536);
		size_t oo = 0;

		if (!obuf) {
			stream->write_function(stream, "conns: out of memory\n");
			return SWITCH_STATUS_SUCCESS;
		}
		switch_mutex_lock(glob->mutex);
		for (i = 0; i < glob->nhandles; i++) {
			tnt_handle_t *h = glob->handles[i];
			int si;

			if (!h)
				continue;
			if (pname && strcasecmp(pname, h->profile_name))
				continue;
			for (si = 0; si < h->pool_size; si++) {
				tnt_session_t *s = &h->sessions[si];
				const tnt_host_cfg_t *ch;
				int64_t idle_ms, now_ms;
				int cur, fd;
				char agebuf[32];
				int64_t age_s;

				/* Snapshot the mutable session fields under its own lock: a
				 * concurrent reconnect rewrites s->cur/s->conn under
				 * conn_locks[si], so reading them under glob->mutex alone is
				 * a data race (glob->mutex does not order against it). The
				 * output is produced AFTER the unlock. */
				if (h->conn_locks[si])
					switch_mutex_lock(h->conn_locks[si]);
				cur = s->cur;
				fd = s->conn.fd;
				now_ms = switch_micro_time_now() / 1000;
				/* keep the same clock as conn.last_used_mono (CLOCK_MONOTONIC);
				 * wall-clock now_ms is used only for the epoch-based age below */
				idle_ms = tnt_mono_ms() - s->conn.last_used_mono;
				if (h->conn_locks[si])
					switch_mutex_unlock(h->conn_locks[si]);
				if (idle_ms < 0)
					idle_ms = 0;

				ch = &h->profile.hosts[cur >= 0 && cur < h->profile.nhosts ? cur : 0];
				age_s = h->created_mono ? (now_ms - h->created_mono) / 1000 : 0;

				if (oo + 512 < 65536) {
					oo += (size_t)snprintf(obuf + oo, 65536 - oo,
										   "[%d] profile=%s conn=%d/%d fd=%d %s%s%s:%u v%s cur=%d queries=%" PRIu64 "%s\n",
										   shown, h->profile_name, si, h->pool_size, fd,
										   ch->use_unix ? "unix:" : "", ch->addr,
										   ch->use_unix ? "" : ":", ch->port,
										   ch->version[0] ? ch->version : "?",
										   cur, __atomic_load_n(&h->n_queries, __ATOMIC_RELAXED),
										   (h->tx_pinned && h->tx_idx == si) ? " [tx]" : "");
					tnt_fmt_age(age_s, agebuf, sizeof(agebuf));
					oo += (size_t)snprintf(obuf + oo, 65536 - oo,
										   "    caller=%s:%d %s idle=%" PRId64 "ms auto_commit=%s last_affected=%d age=%s\n",
										   h->caller_file[0] ? h->caller_file : "?",
										   h->caller_line,
										   h->caller_func[0] ? h->caller_func : "?",
										   idle_ms,
										   h->auto_commit ? "true" : "false",
										   h->affected_rows,
										   agebuf);
				}
				if (fd >= 0)
					up++;
				shown++;
			}
		}
		switch_mutex_unlock(glob->mutex);

		if (!shown)
			oo += (size_t)snprintf(obuf + oo, 65536 - oo, "no active connections%s%s\n",
								   pname ? " for profile '" : "", pname ? pname : "");
		else
			oo += (size_t)snprintf(obuf + oo, 65536 - oo, "%d connection(s), %d up\n", shown, up);
		stream->write_function(stream, "%s", obuf);
		free(obuf);
	} else if (!strcasecmp(sub, "ping")) {
		const char *pname = argc > 1 ? argv[1] : "local";
		tnt_profile_cfg_t prof;
		tnt_session_t s;
		int rc;

		switch_mutex_lock(glob->mutex);
		{
			tnt_profile_cfg_t *fp = find_profile_locked(pname);

			if (!fp) {
				switch_mutex_unlock(glob->mutex);
				stream->write_function(stream, "profile '%s' not found\n", pname);
				goto out;
			}
			prof = *fp;
		}
		switch_mutex_unlock(glob->mutex);

		tnt_session_init(&s, &prof);
		rc = tnt_session_ping(&s);
		stream->write_function(stream, "%s: %s\n", pname, rc == 0 ? "UP" : "DOWN");
		tnt_session_close(&s);
	} else if (!strcasecmp(sub, "check")) {
		const char *pname = argc > 1 ? argv[1] : "local";
		tnt_profile_cfg_t prof;
		int i, up = 0, total = 0;

		switch_mutex_lock(glob->mutex);
		{
			tnt_profile_cfg_t *fp = find_profile_locked(pname);

			if (!fp) {
				switch_mutex_unlock(glob->mutex);
				stream->write_function(stream, "profile '%s' not found\n", pname);
				goto out;
			}
			prof = *fp;
		}
		switch_mutex_unlock(glob->mutex);

		for (i = 0; i < prof.nhosts; i++) {
			tnt_profile_cfg_t one = prof;
			tnt_session_t s;
			const tnt_host_cfg_t *h = &prof.hosts[i];
			int rc;

			one.nhosts = 1;
			one.hosts[0] = prof.hosts[i];
			tnt_session_init(&s, &one);
			rc = tnt_session_ping(&s);
			stream->write_function(stream, "  host[%d] %s%s%s:%u v%s: %s",
								   i,
								   h->use_unix ? "unix:" : "", h->addr,
								   h->use_unix ? "" : ":",
								   h->port, h->version[0] ? h->version : "?",
								   rc == 0 ? "UP" : "DOWN");
			if (rc != 0 && s.conn.error[0])
				stream->write_function(stream, " (%s)", s.conn.error);
			stream->write_function(stream, "\n");
			if (rc == 0)
				up++;
			total++;
			tnt_session_close(&s);
		}
		stream->write_function(stream, "%s: %d/%d hosts up\n", pname, up, total);
	} else if (!strcasecmp(sub, "sql")) {
		const char *pname = argc > 1 ? argv[1] : "local";
		char *q = NULL;
		char wbuf[TNT_RESERVED_MAX][TNT_RESERVED_WORD_LEN];
		const char *words[TNT_RESERVED_MAX];
		int nwords = 0, wi;
		tnt_profile_cfg_t prof;
		tnt_session_t s;
		tnt_result_t res;
		int rc, r;
		const char *qtail = api_cmd_tail(cmd, 2);

		if (!qtail) {
			stream->write_function(stream, "usage: tarantool sql <profile> <query>\n");
			goto out;
		}
		q = strdup(qtail);
		if (!q) {
			stream->write_function(stream, "out of memory\n");
			goto out;
		}
		/* resolve ${...} variables and validate syntax before executing */
		{
			char *resolved = (char *)malloc(strlen(q) * 2 + 64);
			char reason[256];

			if (!resolved) {
				stream->write_function(stream, "out of memory\n");
				free(q);
				goto out;
			}
			if (api_resolve_validate(q, resolved, strlen(q) * 2 + 64,
									 reason, sizeof(reason)) != 0) {
				stream->write_function(stream, "sql error: %s\n", reason);
				free(resolved);
				free(q);
				goto out;
			}
			free(q);
			q = resolved;
		}
		switch_mutex_lock(glob->mutex);
		{
			tnt_profile_cfg_t *fp = find_profile_locked(pname);

			if (!fp) {
				switch_mutex_unlock(glob->mutex);
				free(q);
				stream->write_function(stream, "profile '%s' not found\n", pname);
				goto out;
			}
			prof = *fp;
			/* copy the reserved dictionary under the lock so the pointers
			 * stay valid even if another thread reloads the config */
			nwords = tnt_reserved_snapshot(&glob->rules, wbuf, TNT_RESERVED_MAX);
		}
		switch_mutex_unlock(glob->mutex);
		for (wi = 0; wi < nwords; wi++)
			words[wi] = wbuf[wi];

		tnt_session_init(&s, &prof);
		memset(&res, 0, sizeof(res));	/* zero BEFORE the first execute:
										   an SQL error (e.g. unknown table)
										   leaves nrows/ncols/rows untouched */
		/* apply the same translation as the core path (primaryKeyAdd /
		 * addField injection, CREATE TABLE rewrite, ...) BEFORE quoting */
		{
			tnt_rules_t *rules = NULL;
			tnt_stmt_t stmts[TNT_SQL_MAX_STMTS];
			int n = 0, si;

			switch_mutex_lock(glob->mutex);
			rules = (tnt_rules_t *)malloc(sizeof(*rules));
			if (rules) {
				*rules = glob->rules;
				snprintf(rules->uuid_default, sizeof(rules->uuid_default), "%s", glob->uuid_default_32);
			}
			switch_mutex_unlock(glob->mutex);
			if (!rules) {
				stream->write_function(stream, "out of memory\n");
				free(q);
				goto out;
			}
			n = tnt_sql_split(q, stmts, TNT_SQL_MAX_STMTS);
			for (si = 0; si < n; si++) {
				char *exec;
				int noop = 0;
				tnt_translate_ctx_t ctx;
				char uuidbuf[40];

				memset(&ctx, 0, sizeof(ctx));
				if (tnt_uuidv7(uuidbuf) == 0)
					ctx.core_uuid = uuidbuf;
				ctx.resolver = tnt_resolve_global;
				exec = tnt_rules_translate(rules, &stmts[si], 3, &ctx, &noop);
				if (noop) {
					stream->write_function(stream, "[%d] (no-op)\n", si);
					continue;
				}
				if (!exec) {
					/* pass-through: use the original text */
					size_t l = stmts[si].end - stmts[si].start;

					exec = (char *)malloc(l + 1);
					if (!exec) {
						stream->write_function(stream, "out of memory\n");
						break;
					}
					memcpy(exec, stmts[si].sql + stmts[si].start, l);
					exec[l] = '\0';
				}
				/* quote Tarantool-reserved identifiers so manual queries work too */
				{
					size_t ncap = strlen(exec) * 3 + 64;
					char *nq = (char *)malloc(ncap);

					if (nq) {
						if (tnt_sql_quote_reserved(exec, nq, ncap, words, nwords) == (size_t)-1) {
							free(nq);	/* overflow: keep the unquoted text */
						} else {
							free(exec);
							exec = nq;
						}
					}
				}
				/* full-scan profile: make scans explicit ... */
				if (prof.full_scan) {
					size_t ncap = strlen(exec) * 2 + 64;
					char *nq = (char *)malloc(ncap);

					if (nq && tnt_sql_inject_seqscan(exec, nq, ncap) == 0) {
						free(exec);
						exec = nq;
					} else {
						free(nq);
					}
				}
				rc = tnt_session_execute(&s, exec, 1, &res);
				if (rc != 0) {
					stream->write_function(stream, "[%d] error: %s\n", si,
										   res.error[0] ? res.error : "unknown");
				} else {
					if (res.ncols > 0) {
						int c;
						for (c = 0; c < res.ncols; c++) {
							stream->write_function(stream, "%s%s", c ? "|" : "",
												   res.col_name[c] ? res.col_name[c] : "");
						}
						stream->write_function(stream, "\n");
					}
					for (r = 0; r < res.nrows; r++) {
						int c;
						for (c = 0; c < res.ncols; c++) {
							stream->write_function(stream, "%s%s", c ? "|" : "",
												   res.rows[r][c] ? res.rows[r][c] : "");
						}
						stream->write_function(stream, "\n");
					}
					if (res.nrows == 0) {
						if (res.ncols > 0)
							stream->write_function(stream, "(0 rows)\n");
						else if (res.affected_rows >= 0)
							stream->write_function(stream, "ok (%d rows)\n", res.affected_rows);
						else
							stream->write_function(stream, "ok\n");
					}
				}
				free(exec);
				tnt_result_free(&res);
				memset(&res, 0, sizeof(res));
			}
			free(rules);
		}
		free(q);
		tnt_session_close(&s);
	} else if (!strcasecmp(sub, "translate")) {
		char *q = NULL;
		char pname[64] = "";
		int full_scan = 0;
		tnt_stmt_t stmts[TNT_SQL_MAX_STMTS];
		tnt_rules_t *rules;		/* heap copy: rules carry view bodies and
								   must NOT sit on the API thread's stack */
		int n, i;
		const char *qtail = api_cmd_tail(cmd, 1);

		if (!qtail) {
			stream->write_function(stream, "usage: tarantool translate [<profile>] <query>\n");
			goto out;
		}
		/* [<profile>] <query>: первый токен, совпадающий с именем профиля,
		 * считается профилем; иначе весь хвост — query, профиль — первый
		 * в конфиге */
		{
			char first[64];

			if (api_first_word(qtail, first, sizeof(first))) {
				switch_mutex_lock(glob->mutex);
				if (find_profile_locked(first)) {
					snprintf(pname, sizeof(pname), "%s", first);
					qtail = api_cmd_tail(qtail, 1);
				}
				switch_mutex_unlock(glob->mutex);
			}
		}
		if (!qtail) {
			stream->write_function(stream, "usage: tarantool translate [<profile>] <query>\n");
			goto out;
		}
		q = strdup(qtail);
		if (!q) {
			stream->write_function(stream, "out of memory\n");
			goto out;
		}
		/* resolve ${...} variables and validate syntax before translating */
		{
			char *resolved = (char *)malloc(strlen(q) * 2 + 64);
			char reason[256];

			if (!resolved) {
				stream->write_function(stream, "out of memory\n");
				free(q);
				goto out;
			}
			if (api_resolve_validate(q, resolved, strlen(q) * 2 + 64,
									 reason, sizeof(reason)) != 0) {
				stream->write_function(stream, "translate error: %s\n", reason);
				free(resolved);
				free(q);
				goto out;
			}
			free(q);
			q = resolved;
		}
		/* full_scan профиля (явного или первого в конфиге) */
		switch_mutex_lock(glob->mutex);
		if (pname[0]) {
			tnt_profile_cfg_t *fp = find_profile_locked(pname);

			if (fp)
				full_scan = fp->full_scan;
		} else if (glob->nprofiles > 0) {
			full_scan = glob->profiles[0].full_scan;
		}
		switch_mutex_unlock(glob->mutex);

		switch_mutex_lock(glob->mutex);
		rules = (tnt_rules_t *)malloc(sizeof(*rules));
		if (rules) {
			*rules = glob->rules;
			snprintf(rules->uuid_default, sizeof(rules->uuid_default), "%s", glob->uuid_default_32);
		}
		switch_mutex_unlock(glob->mutex);
		if (!rules) {
			stream->write_function(stream, "out of memory\n");
			free(q);
			goto out;
		}

		n = tnt_sql_split(q, stmts, TNT_SQL_MAX_STMTS);
		for (i = 0; i < n; i++) {
			char *out;
			int noop = 0;
			tnt_translate_ctx_t ctx;
			char uuidbuf[40];

			memset(&ctx, 0, sizeof(ctx));
			if (tnt_uuidv7(uuidbuf) == 0)
				ctx.core_uuid = uuidbuf;
			ctx.resolver = tnt_resolve_global;
			out = tnt_rules_translate(rules, &stmts[i], 3, &ctx, &noop);
			if (noop)
				stream->write_function(stream, "[%d] (no-op)\n", i);
			else if (out) {
				if (full_scan) {
					size_t ncap = strlen(out) * 2 + 64;
					char *nb = (char *)malloc(ncap);

					if (nb && tnt_sql_inject_seqscan(out, nb, ncap) == 0) {
						free(out);
						out = nb;
					} else {
						free(nb);
					}
				}
				stream->write_function(stream, "[%d] %s;\n", i, out);
				free(out);
			} else {
				stream->write_function(stream, "[%d] (error)\n", i);
			}
		}
		free(rules);
		free(q);
	} else {
		stream->write_function(stream, "Unknown command '%s'\n", sub);
		stream->write_function(stream, "Usage: %s\n", SWITCH_DATABASE_API_SYNTAX);
	}

out:
	switch_safe_free(mycopy);
	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* <maintenance> background thread                                    */
/* ------------------------------------------------------------------ */

static switch_thread_t *maint_thread = NULL;
static int maint_thread_running = 0;

/* tnt_maint_replace_now() was replaced by tnt_maint_expand() (see above):
 * it handles ${now} plus the extended variable set. */

/* Run one <sql> body (already ${now}-expanded): split on ';' and execute
 * each statement through the normal pipeline (translate + quote_reserved).
 * A failing statement is logged but does not stop the remaining ones. */
static void tnt_maint_execute_sql(tnt_session_t *s, const tnt_rules_t *rules,
								  const char *profile, const char *sql)
{
	tnt_stmt_t stmts[TNT_SQL_MAX_STMTS];
	tnt_translate_ctx_t ctx;
	const char *words[TNT_RESERVED_MAX];
	int nw = tnt_reserved_ptr_list(rules, words, TNT_RESERVED_MAX);
	int n = tnt_sql_split(sql, stmts, TNT_SQL_MAX_STMTS);
	int i;

	memset(&ctx, 0, sizeof(ctx));
	for (i = 0; i < n; i++) {
		char *tr, *final;
		size_t ncap;
		tnt_result_t res;
		int rc, noop = 0;

		/* unload/stop: do not start another network round-trip */
		if (!maint_thread_running)
			break;
		if (tnt_debug_active(profile))
			tnt_debug_log(profile, "maintenance:in", __FILE__, __func__, __LINE__, stmts[i].sql);
		tr = tnt_rules_translate(rules, &stmts[i], 3, &ctx, &noop);
		if (noop || !tr)
			continue;
		ncap = strlen(tr) * 3 + 64;
		final = (char *)malloc(ncap);
		if (!final) {
			free(tr);
			continue;
		}
		if (tnt_sql_quote_reserved(tr, final, ncap, words, nw) == (size_t)-1) {
			free(final);
			final = tr;		/* overflow: keep the unquoted text */
		} else {
			free(tr);
		}
		/* full-scan profile: make scans explicit (the fork has no
		 * sql_full_scan session variable, so FROM SEQSCAN t is required) */
		if (s->cfg->full_scan) {
			size_t ncap2 = strlen(final) * 2 + 64;
			char *nb = (char *)malloc(ncap2);

			if (nb && tnt_sql_inject_seqscan(final, nb, ncap2) == 0) {
				free(final);
				final = nb;
			} else {
				free(nb);
			}
		}

		memset(&res, 0, sizeof(res));
		if (tnt_debug_active(profile))
			tnt_debug_log(profile, "maintenance:out", __FILE__, __func__, __LINE__, final);
		rc = tnt_session_execute(s, final, 1, &res);
		if (rc != 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> profile=%s statement failed: %s\n",
							  profile, res.error[0] ? res.error : "unknown error");
		}
		tnt_result_free(&res);
		free(final);
	}
}

/* One maintenance round: snapshot config, group the sql entries by profile
 * and run each group in a single session. The module is a generic driver and
 * does not depend on any endpoint module (e.g. mod_sofia): the configured SQL
 * runs as-is; missing tables surface as per-statement WARNINGs. All heavy data
 * lives on the heap (stack-safety rule from the load fix). */
static void tnt_maint_iteration(void)
{
	tnt_maint_sql_t *snap;
	tnt_rules_t *rr;
	time_t now;
	int n, i, j;

	snap = (tnt_maint_sql_t *)malloc(sizeof(tnt_maint_sql_t) * TNT_MAINT_MAX);
	rr = (tnt_rules_t *)malloc(sizeof(*rr));
	if (!snap || !rr) {
		free(snap);
		free(rr);
		return;
	}

	switch_mutex_lock(glob->mutex);
	n = glob->nmaint_sql;
	for (i = 0; i < n && i < TNT_MAINT_MAX; i++)
		snap[i] = glob->maint_sql[i];
	*rr = glob->rules;
	switch_mutex_unlock(glob->mutex);

	now = switch_epoch_time_now(NULL);

	for (i = 0; i < n; i++) {
		tnt_profile_cfg_t prof;
		tnt_session_t s;
		int found = 0, seen = 0;

		/* unload/stop: abort the remaining profiles */
		if (!maint_thread_running)
			break;
		/* already processed in this round? */
		for (j = 0; j < i; j++) {
			if (!strcasecmp(snap[j].profile, snap[i].profile)) {
				seen = 1;
				break;
			}
		}
		if (seen)
			continue;

		switch_mutex_lock(glob->mutex);
		if (tnt_maint_profile_exists(glob, snap[i].profile)) {
			prof = *find_profile_locked(snap[i].profile);
			found = 1;
		}
		switch_mutex_unlock(glob->mutex);
		if (!found) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> profile '%s' gone after reload, skipped\n",
							  snap[i].profile);
			continue;
		}

		tnt_session_init(&s, &prof);
		if (tnt_session_open(&s) != 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_tarantool: <maintenance> profile '%s' unreachable, skipped\n",
							  snap[i].profile);
			tnt_session_close(&s);
			continue;
		}
		for (j = i; j < n; j++) {
			char expanded[TNT_MAINT_SQL_LEN + 32];

			if (!maint_thread_running)
				break;
			if (strcasecmp(snap[j].profile, snap[i].profile))
				continue;
			{
				char badvar[128];

				if (tnt_maint_expand(snap[j].sql, expanded, sizeof(expanded), now,
									 badvar, sizeof(badvar)) != 0) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "mod_tarantool: <maintenance> profile=%s expansion "
									  "failed (%s), entry skipped\n  sql: %.1024s\n",
									  snap[j].profile, badvar, snap[j].sql);
					continue;
				}
			}
			tnt_maint_execute_sql(&s, rr, snap[j].profile, expanded);
		}
		tnt_session_close(&s);
	}

	switch_mutex_lock(glob->mutex);
	glob->maint_last_run_mono = switch_micro_time_now() / 1000;
	glob->maint_runs++;
	switch_mutex_unlock(glob->mutex);

	free(snap);
	free(rr);
}

static void *SWITCH_THREAD_FUNC tnt_maint_run(switch_thread_t *thread, void *obj)
{
	(void) thread;
	(void) obj;

	while (maint_thread_running) {
		int interval;

		switch_mutex_lock(glob->mutex);
		interval = glob->maint_enabled ? glob->maint_interval : 0;
		switch_mutex_unlock(glob->mutex);

		if (interval > 0)
			tnt_maint_iteration();

		/* sleep in small steps so shutdown can interrupt quickly; a reload
		 * (maint_wakeup) aborts the rest of the sleep and re-reads the
		 * config immediately (enable/interval/<sql> hot-applied) */
		{
			int ms = interval > 0 ? interval * 1000 : 2000;

			while (ms > 0 && maint_thread_running) {
				switch_sleep(250000);	/* microseconds */
				ms -= 250;
				if (__atomic_exchange_n(&maint_wakeup, 0, __ATOMIC_ACQ_REL)) {
					ms = 0;
				}
			}
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* module lifecycle                                                    */
/* ------------------------------------------------------------------ */

SWITCH_MODULE_LOAD_FUNCTION(mod_tarantool_load)
{
	switch_database_interface_t *database_interface;
	switch_api_interface_t *api_interface;
	switch_status_t cfg_st = SWITCH_STATUS_SUCCESS;

	glob = (tnt_global_t *)malloc(sizeof(*glob));
	if (!glob)
		return SWITCH_STATUS_TERM;
	memset(glob, 0, sizeof(*glob));

	glob->pool = pool;
	if (switch_mutex_init(&glob->mutex, SWITCH_MUTEX_NESTED, pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "mod_tarantool: cannot init mutex\n");
		free(glob);
		glob = NULL;
		return SWITCH_STATUS_TERM;
	}

	/* runtime SQL statistics ("tarantool sqlstats ..."); disabled until
	 * explicitly switched on, filter defaults to "all" */
	tnt_stats_init(&glob->stats);
	if (switch_mutex_init(&glob->stats_mutex, SWITCH_MUTEX_NESTED, pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_tarantool: cannot init stats mutex\n");
		switch_mutex_destroy(glob->mutex);
		free(glob);
		glob = NULL;
		return SWITCH_STATUS_TERM;
	}

	/* statement translate cache ("tarantool cache ..."); the enabled flag
	 * and contents are armed by config_load() (which must run after this) */
	tnt_tcache_init(&glob->tcache, TNT_TCACHE_MAX);
	if (switch_mutex_init(&glob->cache_mutex, SWITCH_MUTEX_NESTED, pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_tarantool: cannot init cache mutex\n");
		switch_mutex_destroy(glob->stats_mutex);
		switch_mutex_destroy(glob->mutex);
		free(glob);
		glob = NULL;
		return SWITCH_STATUS_TERM;
	}

	cfg_st = config_load();
	if (cfg_st != SWITCH_STATUS_SUCCESS) {
		if (tnt_cfg_view_fatal) {
			/* a <views> body exceeds TNT_VIEW_BODY_LEN: refuse to start
			 * (the CRIT detail was already printed while parsing) */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
							  "mod_tarantool: module load aborted: <views> body exceeds %d bytes; "
							  "fix tarantool.conf.xml and retry\n", TNT_VIEW_BODY_LEN);
			/* both mutexes were created before config_load(): release
			 * them, otherwise the aborted load leaks two mutexes */
			if (glob->cache_mutex)
				switch_mutex_destroy(glob->cache_mutex);
			if (glob->stats_mutex)
				switch_mutex_destroy(glob->stats_mutex);
			switch_mutex_destroy(glob->mutex);
			free(glob);
			glob = NULL;
			return SWITCH_STATUS_TERM;
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_tarantool: cannot load tarantool.conf.xml\n");
		/* continue with empty config: still usable via API */
	}

	/* <maintenance>: the background thread is ALWAYS started (regardless of
	 * the current enable flag) so that "tarantool reload" can turn the
	 * section on/off at runtime without reloading the module. The loop reads
	 * the effective flags on every iteration and simply idles while disabled.
	 * NULL attr => APR default stack; the thread keeps all heavy snapshots on
	 * the heap, so its stack usage stays tiny. */
	if (!maint_thread) {
		maint_thread_running = 1;
		switch_thread_create(&maint_thread, NULL, tnt_maint_run, NULL, pool);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "mod_tarantool: maintenance thread started (%s at load)\n",
						  glob->maint_enabled ? "enabled" : "disabled");
	}

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	MODULE_INTERFACE = *module_interface;

	database_interface = (switch_database_interface_t *)
		switch_loadable_module_create_interface(*module_interface, SWITCH_DATABASE_INTERFACE);
	database_interface->flags = 0;
	database_interface->interface_name = "tarantool";
	database_interface->prefixes = (char **)calloc(2, sizeof(char *));
	database_interface->prefixes[0] = strdup("tarantool");
	database_interface->handle_new = tnt_handle_new;
	database_interface->handle_destroy = tnt_handle_destroy;
	database_interface->flush = tnt_handle_flush;
	database_interface->exec_detailed = tnt_exec_detailed;
	database_interface->exec_string = tnt_exec_string;
	database_interface->sql_set_auto_commit_attr = tnt_set_auto_commit;
	database_interface->commit = tnt_commit;
	database_interface->rollback = tnt_rollback;
	database_interface->callback_exec_detailed = tnt_callback_exec_detailed;
	database_interface->affected_rows = tnt_affected_rows;

	api_interface = (switch_api_interface_t *)
		switch_loadable_module_create_interface(*module_interface, SWITCH_API_INTERFACE);
	api_interface->interface_name = "tarantool";
	api_interface->desc = "Tarantool Core DB driver control";
	api_interface->function = api_tarantool;
	api_interface->syntax = SWITCH_DATABASE_API_SYNTAX;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "mod_tarantool loaded\n");
	tnt_event_emit("module-load", "",
				   cfg_st == SWITCH_STATUS_SUCCESS ? "ok" : "config-load-failed");
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_tarantool_shutdown)
{
	switch_status_t thr_ret = SWITCH_STATUS_SUCCESS;

	tnt_event_emit("module-unload", "", "ok");

	/* stop the <maintenance> thread first, it touches glob */
	maint_thread_running = 0;
	if (maint_thread) {
		switch_thread_join(&thr_ret, maint_thread);
		maint_thread = NULL;
	}

	if (glob) {
		int ri;

		if (glob->cache_mutex) {
			switch_mutex_lock(glob->cache_mutex);
			tnt_tcache_invalidate(&glob->tcache);
			switch_mutex_unlock(glob->cache_mutex);
			switch_mutex_destroy(glob->cache_mutex);
		}
		if (glob->stats_mutex)
			switch_mutex_destroy(glob->stats_mutex);
		/* release retired rules snapshots (no handle can reference them
		 * after the maintenance thread stopped and the core DB is gone) */
		for (ri = 0; ri < glob->nrules_retired; ri++)
			free(glob->rules_retired[ri].rules);
		glob->nrules_retired = 0;
		switch_mutex_destroy(glob->mutex);
		free(glob);
		glob = NULL;
	}
	/* destroy the shared circuit-breaker registry (mutex/cond) */
	tnt_cb_shutdown();
	return SWITCH_STATUS_UNLOAD;
}
