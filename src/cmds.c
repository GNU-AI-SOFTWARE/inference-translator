/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * client.c -- The phase 2 `inference` client (SPEC.md section 12).
 *
 * Minimal interactive IHM: colored banner, multi-line input in raw
 * termios mode, the frozen slash commands (/editor, /task, /submit,
 * /status, /quit), $EDITOR integration on a /tmp file, and a
 * narration line naming the POSIX node involved at each step.
 *
 * The client only ever talks to the mount point through plain POSIX
 * open/read/write: default /inference, overridable with --mount or
 * $INFERENCE_MOUNT (used by the tests against a fake tree).
 *
 * No TUI library: raw termios + ANSI codes, NO_COLOR honored, and the
 * interactive mode refuses to start without a terminal (exit 2).
 */

/* The interactive mode uses POSIX cbreak termios, NOT cfmakeraw():
 * cfmakeraw() clears OPOST (hence ONLCR), and then every '\n' printed
 * by the program moves down one line without returning to column 0 -
 * the staircase display.  With OPOST|ONLCR kept, a plain '\n' is
 * post-processed to CR LF as POSIX specifies. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "inference.h"
#include "client_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef VERSION
# ifdef PACKAGE_VERSION
#  define VERSION PACKAGE_VERSION
# else
#  define VERSION "0.1.0"
# endif
#endif

/* /watch — phase 4: follow a run on the orchestrator: poll the type 2
 * status until a terminal state, then show the type 3 result
 * (highlighted JSON, output printed typewriter-style). */
void
cmd_watch (void)
{
    char status[INF_JSON_MAX];
    narrate_orch ("read", "status");
    if (orch_read ("status", status, sizeof status) < 0)
      {
        printf ("  orchestrateur injoignable: %s non monté ?\n"
                "  settrans -a %s orchestrator-translator ...\n",
                g_orch, g_orch);
        return;
      }

    static const char frames[] = "|/-\\";
    char state[64] = "";
    bool terminal = false;
    printf ("  surveillance ");
    fflush (stdout);
    for (int i = 0; i < 100 && !terminal; i++)
      {
        if (orch_read ("status", status, sizeof status) < 0)
            break;
        status[strcspn (status, "\r\n")] = '\0';
        if (inf_json_str_field (status, "state", state, sizeof state) != 0)
            break;
        terminal = strcmp (state, "done") == 0 || strcmp (state, "failed") == 0
                   || strcmp (state, "idle") == 0;
        if (!terminal)
          {
            printf ("\r  surveillance %c  state=%s ", frames[i % 4], state);
            fflush (stdout);
            usleep (200 * 1000);
          }
      }
    printf ("\r                       \r");
    fflush (stdout);

    char hl[INF_JSON_MAX * 4];
    inf_json_highlight (hl, sizeof hl, status, inf_client_color ());
    printf ("  status: %s\n", hl);
    double run_id = 0;
    (void) inf_json_num_field (status, "run_id", &run_id);
    const char *a = state_ansi (state);
    if (*a)
        printf ("  run #%.0f, état: %s%s\033[0m\n", run_id, a, state);
    else
        printf ("  run #%.0f, état: %s\n", run_id, state);
    if (strcmp (state, "idle") == 0)
      {
        printf ("  aucun run en cours: /submit d'abord, ou lancez un\n"
                "  descripteur sur %s (l'orchestrateur lira /inference/request)\n",
                g_orch);
        return;
      }

    char result[INF_JSON_MAX];
    narrate_orch ("read", "result");
    if (orch_read ("result", result, sizeof result) < 0)
      {
        printf ("  result illisible\n");
        return;
      }
    result[strcspn (result, "\r\n")] = '\0';
    if (strstr (result, "\"empty\"") != NULL)
      {
        printf ("  aucun résultat disponible ({\"empty\": true})\n");
        return;
      }
    inf_json_highlight (hl, sizeof hl, result, inf_client_color ());
    printf ("  result: %s\n", hl);

    char output[INF_JSON_MAX];
    if (inf_json_str_field (result, "output", output, sizeof output) == 0)
      {
        printf ("  output: ");
        fflush (stdout);
        size_t n = strlen (output);
        if (n > 4000)
            n = 4000;
        for (size_t i = 0; i < n; i++)
          {
            putchar (output[i]);
            fflush (stdout);
            usleep (12 * 1000);
          }
        printf ("\n");
      }
    double conf = 0.0;
    if (inf_json_num_field (result, "confidence", &conf) == 0)
      {
        const char *c = !inf_client_color () ? ""
            : conf >= 0.8 ? "\033[32m" : conf >= 0.5 ? "\033[33m" : "\033[1;31m";
        printf ("  confiance: %s%.3f\033[0m\n", c, conf);
      }
}

/* /history — list the session history (most recent last, like the
 * `history` builtin); up/down arrows recall entries at the prompt. */
void
cmd_history (void)
{
    printf ("  historique (%zu entrée%s, %s) :\n", g_hist.count,
            g_hist.count > 1 ? "s" : "", g_hist_path);
    for (size_t i = 0; i < g_hist.count; i++)
        printf ("  %4zu  %s\n", i + 1, inf_history_get (&g_hist, i));
}

/* /uptime — client version, translator version (read from
 * <mount>/version) and the session uptime. */
void
cmd_uptime (void)
{
    char up[64];
    inf_format_uptime (up, sizeof up,
                       (long) difftime (time (NULL), g_start));
    printf ("  client: inference (GNU AI) %s, uptime: %s\n", VERSION, up);
    char ver[512];
    narrate ("read", INF_NODE_VERSION);
    if (read_node (INF_NODE_VERSION, ver, sizeof ver) < 0)
        printf ("  translator: version illisible (non monté ?)\n");
    else
      {
        ver[strcspn (ver, "\r\n")] = '\0';
        printf ("  translator: %s\n", ver);
      }
}

/* --- /fetch: an HTML page through httpfs ----------------------------- */

#define FETCH_MOUNT     "/page"
#define FETCH_MAX_BODY  (4 * 1024 * 1024)   /* one HF tree page (~1000 entries) is ~200 KB */
#define FETCH_PREVIEW   4000

/* find_httpfs — locate the httpfs translator binary: $HTTPFS_BIN,
   then the usual install/build locations, then PATH (settrans will
   resolve a bare name). */
static const char *
find_httpfs (void)
{
    const char *env = getenv ("HTTPFS_BIN");
    if (env != NULL && env[0] != '\0' && access (env, X_OK) == 0)
        return env;
    if (access ("/usr/local/bin/httpfs", X_OK) == 0)
        return "/usr/local/bin/httpfs";
    if (access ("/root/httpfs-translator/src/httpfs", X_OK) == 0)
        return "/root/httpfs-translator/src/httpfs";
    if (access ("/root/GNU-AI/httpfs-translator/src/httpfs", X_OK) == 0)
        return "/root/GNU-AI/httpfs-translator/src/httpfs";
    if (access ("/root/src/httpfs-translator/src/httpfs", X_OK) == 0)
        return "/root/src/httpfs-translator/src/httpfs";
    return "httpfs";
}

/* shell_quote — copy S into DST as a single-quoted /bin/sh word.
 * A single quote inside a single-quoted word is emitted the POSIX way:
 * close the quote ('), an escaped quote (\'), reopen the quote (') —
 * i.e. the 4 characters '\'' — never a bare backslash inside quotes. */
static void
shell_quote (char *dst, size_t dstsz, const char *s)
{
    size_t n = 0;
    if (dstsz == 0)
        return;
    dst[n++] = '\'';
    for (const char *p = s; *p != '\0' && n + 6 <= dstsz; p++)
      {
        if (*p == '\'')
          {
            dst[n++] = '\'';    /* close the current quoted word */
            dst[n++] = '\\';
            dst[n++] = '\'';    /* escaped quote, outside any quotes */
            dst[n++] = '\'';    /* reopen the quoted word */
          }
        else
            dst[n++] = *p;
      }
    dst[n++] = '\'';
    dst[n] = '\0';
}

/* run_python — run the trainer WITHOUT a shell: fork + execvp, so no
 * argument value (/--out, /--cache, /--topology, db name) can ever be
 * interpreted by /bin/sh (injection).  Returns the exit status, or -1. */
static int
run_python (const char *script, const char *db, const char *out,
            const char *topo, long epochs, const char *cache)
{
  char ep[24];
  char *argv[16];
  int i = 0;
  pid_t pid;
  int st = -1;

  snprintf (ep, sizeof ep, "%ld", epochs);
  argv[i++] = (char *) "python3";
  argv[i++] = (char *) script;
  argv[i++] = (char *) "--db";
  argv[i++] = (char *) db;
  argv[i++] = (char *) "--out";
  argv[i++] = (char *) out;
  argv[i++] = (char *) "--topology";
  argv[i++] = (char *) topo;
  argv[i++] = (char *) "--epochs";
  argv[i++] = ep;
  if (cache != NULL && cache[0] != '\0')
    {
      argv[i++] = (char *) "--cache";
      argv[i++] = (char *) cache;
    }
  argv[i] = NULL;

  pid = fork ();
  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      execvp ("python3", argv);
      _exit (127);
    }
  while (waitpid (pid, &st, 0) < 0 && errno == EINTR)
    ;
  return WIFEXITED (st) ? WEXITSTATUS (st) : -1;
}

/* narrate_path — narration for an absolute path outside g_mount
   (e.g. /llm1, /page): narrate() would wrongly prefix g_mount. */
static void
narrate_path (const char *verb, const char *path)
{
    if (inf_client_color ())
        printf ("\033[2m→ %s %s\033[0m\n", verb, path);
    else
        printf ("→ %s %s\n", verb, path);
}

/* dns_ensure_host — auto-DNS: when the host of URL is not an IP
   literal and /etc/hosts does not know it, resolve it once (getent)
   and append "IP host" to /etc/hosts, so httpfs — which relies on the
   system resolver — can reach it even when the VM has no working DNS.
   Best effort: every failure is only reported, never fatal. */
static void
dns_ensure_host (const char *url)
{
    char host[256];
    if (!inf_url_host (url, host, sizeof host))
        return;
    bool is_ip = true;
    for (const char *p = host; *p != '\0'; p++)
        if (!((*p >= '0' && *p <= '9') || *p == '.'))
          {
            is_ip = false;
            break;
          }
    if (is_ip)
        return;                         /* IP literal: nothing to add */
    /* The host is written verbatim into /etc/hosts below: only accept
       the hostname charset, otherwise a URL like
       "http://evil\n127.0.0.1 attacker/" could inject extra lines. */
    if (host[0] == '\0')
        return;
    for (const char *p = host; *p != '\0'; p++)
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '-'))
          {
            printf ("  DNS: hote %s rejeté (caractères invalides) — "
                    "/etc/hosts inchangé\n", host);
            return;
          }
    char hosts[65536];
    ssize_t hn = 0;
    int fd = open ("/etc/hosts", O_RDONLY);
    if (fd >= 0)
      {
        hn = read (fd, hosts, sizeof hosts - 1);
        close (fd);
        if (hn < 0)
            hn = 0;
      }
    hosts[hn] = '\0';
    if (inf_hosts_has (hosts, host))
        return;                         /* already mapped */
    char q[300];
    char cmd[600];
    shell_quote (q, sizeof q, host);
    snprintf (cmd, sizeof cmd, "getent ahostsv4 %s 2>/dev/null | head -1", q);
    FILE *f = popen (cmd, "r");
    if (f == NULL)
        return;
    char line[512];
    char ip[64] = "";
    if (fgets (line, sizeof line, f) != NULL)
        sscanf (line, "%63s", ip);
    pclose (f);
    if (ip[0] == '\0')
      {
        /* No answer: in a QEMU user-net VM the DNS forwarder is
           10.0.2.3; when /etc/resolv.conf has no nameserver at all,
           append it (root) and retry once. */
        char rc[8192];
        ssize_t rn = 0;
        int rfd = open ("/etc/resolv.conf", O_RDONLY);
        if (rfd >= 0)
          {
            rn = read (rfd, rc, sizeof rc - 1);
            close (rfd);
            if (rn < 0)
                rn = 0;
          }
        rc[rn] = '\0';
        if (strstr (rc, "nameserver") == NULL)
          {
            rfd = open ("/etc/resolv.conf", O_WRONLY | O_APPEND | O_CREAT,
                        0644);
            if (rfd >= 0)
              {
                (void) write (rfd, "nameserver 10.0.2.3\n", 20);
                close (rfd);
                printf ("  DNS: aucun nameserver dans /etc/resolv.conf — "
                        "ajout de 10.0.2.3 (DNS QEMU user-net), nouvel essai\n");
                FILE *f2 = popen (cmd, "r");
                if (f2 != NULL)
                  {
                    if (fgets (line, sizeof line, f2) != NULL)
                        sscanf (line, "%63s", ip);
                    pclose (f2);
                  }
              }
          }
      }
    if (ip[0] == '\0')
      {
        printf ("  DNS: %s introuvable (getent) — /etc/hosts inchangé\n"
                "  (VM QEMU user-net : vérifiez « nameserver 10.0.2.3 » dans "
                "/etc/resolv.conf)\n", host);
        return;
      }
    fd = open ("/etc/hosts", O_WRONLY | O_APPEND);
    if (fd < 0)
      {
        printf ("  DNS: /etc/hosts non inscriptible (%s) — relancez en root\n",
                strerror (errno));
        return;
      }
    char entry[400];
    int m = snprintf (entry, sizeof entry, "%s %s\n", ip, host);
    if (m > 0)
        (void) write (fd, entry, (size_t) m);
    close (fd);
    printf ("  DNS: %s -> %s ajouté à /etc/hosts\n", host, ip);
}

/* fetch_url_h — mount httpfs on /page for URL, wait for the HEAD probe,
 * read the body, and (when HEADERS is non-NULL) the raw probe headers
 * (Link rel="next" pagination cursor of the HF tree API).
 * Returns 0 when an HTTP status was obtained (even "000": the probe
 * failed, *out_status == 0 and *out_body == NULL), -1 when the
 * mount/probe failed.  On success *out_body is malloc'd (NULL when
 * there is no body); the caller frees it. */
static int
fetch_url_h (const char *url, long *out_status, char **out_body,
             size_t *out_len, char *headers, size_t hsz)
{
    *out_body = NULL;
    *out_len = 0;
    dns_ensure_host (url);
    char q[2048];
    char b[2048];
    char cmd[4600];
    shell_quote (q, sizeof q, url);
    shell_quote (b, sizeof b, find_httpfs ());
    /* Host mode (no settrans/Hurd): fall back to curl directly. */
    if (system ("command -v settrans >/dev/null 2>&1") != 0)
      {
        /* Private temp dir + mkstemp: the old /tmp/gnuai-fetch-<pid>
           names were predictable, so a local attacker could pre-plant
           symlinks there and clobber arbitrary files through curl's
           -o and the shell redirection.  mkdtemp/mkstemp create with
           O_EXCL inside a 0700 directory, and the paths are quoted
           before going into system(). */
        char tmpdir[] = "/tmp/gnuai-fetch-XXXXXX";
        if (mkdtemp (tmpdir) == NULL)
          {
            printf ("  \xc3\xa9" "chec de cr\xc3\xa9" "ation du r\xc3\xa9"
                    "pertoire temporaire (%s)\n", strerror (errno));
            return -1;
          }
        char tmp[80], code[88];
        snprintf (tmp, sizeof tmp, "%s/body-XXXXXX", tmpdir);
        snprintf (code, sizeof code, "%s/code-XXXXXX", tmpdir);
        int tfd = mkstemp (tmp);
        int cfd = mkstemp (code);
        if (tfd < 0 || cfd < 0)
          {
            if (tfd >= 0)
                close (tfd);
            if (cfd >= 0)
                close (cfd);
            rmdir (tmpdir);
            printf ("  \xc3\xa9" "chec de cr\xc3\xa9" "ation des fichiers "
                    "temporaires (%s)\n", strerror (errno));
            return -1;
          }
        close (tfd);
        close (cfd);
        char qtmp[96], qcode[104];
        shell_quote (qtmp, sizeof qtmp, tmp);
        shell_quote (qcode, sizeof qcode, code);
        snprintf (cmd, sizeof cmd,
                  "curl -4 -sL --max-time 120 -o %s -w '%%{http_code}' %s > %s 2>/dev/null",
                  qtmp, q, qcode);
        printf ("\xe2\x86\x92 fetch %s (curl, mode h\xc3\xb4te)\n", url);
        if (system (cmd) != 0)
          {
            printf ("  \xc3\xa9" "chec du t\xc3\xa9l\xc3\xa9" "chargement (curl)\n");
            unlink (tmp);
            unlink (code);
            rmdir (tmpdir);
            return -1;
          }
        long status = 0;
        FILE *cf = fopen (code, "r");
        if (cf != NULL)
          {
            if (fscanf (cf, "%ld", &status) != 1)
                status = 0;
            fclose (cf);
          }
        *out_status = status;
        if (headers != NULL && hsz > 0)
          {
            snprintf (cmd, sizeof cmd,
                      "curl -4 -sIL --max-time 60 %s 2>/dev/null", q);
            FILE *hp = popen (cmd, "r");
            if (hp != NULL)
              {
                size_t hw = 0;
                char hline[2048];
                while (hw + 1 < hsz && fgets (hline, sizeof hline, hp) != NULL)
                  {
                    size_t hl = strlen (hline);
                    if (hw + hl >= hsz)
                        break;
                    memcpy (headers + hw, hline, hl);
                    hw += hl;
                  }
                headers[hw] = '\0';
                pclose (hp);
              }
          }
        FILE *bf = fopen (tmp, "rb");
        if (bf == NULL)
          {
            unlink (tmp);
            unlink (code);
            rmdir (tmpdir);
            *out_status = 0;
            return 0;
          }
        char *body = malloc (FETCH_MAX_BODY + 1);
        if (body == NULL)
          {
            fclose (bf);
            unlink (tmp);
            unlink (code);
            rmdir (tmpdir);
            printf ("  ENOMEM\n");
            return -1;
          }
        size_t total = fread (body, 1, FETCH_MAX_BODY, bf);
        fclose (bf);
        body[total] = '\0';
        unlink (tmp);
        unlink (code);
        rmdir (tmpdir);
        *out_body = body;
        *out_len = total;
        return 0;
      }
    /* Robust remount: kill any previous translator on FETCH_MOUNT and
       retry the activation — on Hurd the removal can lag slightly and a
       bare "settrans -a" then fails with EBUSY ("Device or resource
       busy") when two fetches follow each other. */
    snprintf (cmd, sizeof cmd,
              "i=0; while [ $i -lt 6 ]; do "
              "settrans -g -f " FETCH_MOUNT " 2>/dev/null; "
              "sleep 1; "
              "rm -rf " FETCH_MOUNT " 2>/dev/null; "
              "touch " FETCH_MOUNT "; "
              "if settrans -a " FETCH_MOUNT " %s %s 2>/dev/null; then exit 0; fi; "
              "i=$((i+1)); done; exit 1", b, q);
    printf ("→ mount %s %s sur " FETCH_MOUNT "\n", b, url);
    if (system (cmd) != 0)
      {
        printf ("  échec du montage (settrans + httpfs requis, root, Hurd)\n");
        return -1;
      }

    /* Wait for the HEAD probe: /page/status appears once it is done. */
    char val[64];
    long status = -1;
    for (int i = 0; i < 75; i++)            /* ~15 s */
      {
        ssize_t n = read_node_m (FETCH_MOUNT, "status", val, sizeof val);
        if (n > 0)
          {
            status = strtol (val, nullptr, 10);
            break;
          }
        usleep (200 * 1000);
      }
    if (status < 0)
      {
        printf ("  " FETCH_MOUNT "/status illisible après ~15 s\n"
                "  translator: ");
        fflush (stdout);
        system ("settrans -p " FETCH_MOUNT " 2>&1 | head -1");
        printf ("  (translator vivant mais sonde HEAD en échec -> DNS/réseau ?\n"
                "   essayez une IP directe: /fetch http://93.184.216.34)\n");
        return -1;
      }
    *out_status = status;
    if (status == 0)
        return 0;                       /* transport error in headers */

    char *body = malloc (FETCH_MAX_BODY + 1);
    if (body == nullptr)
      {
        printf ("  ENOMEM\n");
        return -1;
      }
    ssize_t total = read_node_m (FETCH_MOUNT, "content", body,
                                 FETCH_MAX_BODY + 1);
    if (total < 0)
      {
        printf ("  lecture de " FETCH_MOUNT "/content impossible\n");
        free (body);
        return -1;
      }
    *out_body = body;
    *out_len = (size_t) total;
    if (headers != NULL && hsz > 0)
      {
        ssize_t hn = read_node_m (FETCH_MOUNT, "headers", headers, hsz);
        if (hn < 0)
            headers[0] = '\0';
      }
    return 0;
}

static int
fetch_url (const char *url, long *out_status, char **out_body,
           size_t *out_len)
{
    return fetch_url_h (url, out_status, out_body, out_len, NULL, 0);
}

static void
print_http_status (long status)
{
    const char *a = "";
    if (inf_client_color ())
        a = (status >= 200 && status < 300) ? "\033[32m"
            : (status == 0 ? "\033[1;31m" : "\033[33m");
    if (*a)
        printf ("  status HTTP: %s%ld\033[0m\n", a, status);
    else
        printf ("  status HTTP: %ld\n", status);
}

void
cmd_fetch (const char *arg)
{
    char urlbuf[2048];
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage: /fetch URL (http://... ou https://...)\n");
        return;
      }
    snprintf (urlbuf, sizeof urlbuf, "%s", arg);
    inf_url_trim (urlbuf);
    arg = urlbuf;
    if (!inf_url_valid (arg))
      {
        printf ("  URL invalide: http:// ou https:// suivi d'un hôte requis\n");
        return;
      }
    long status;
    char *body;
    size_t blen;
    if (fetch_url (arg, &status, &body, &blen) != 0)
        return;
    print_http_status (status);
    if (status == 0)
      {
        /* "000": the HEAD probe failed; /page/headers holds the
           transport error text (curl) thanks to the httpfs fix. */
        char errbuf[512];
        ssize_t en = read_node_m (FETCH_MOUNT, "headers", errbuf,
                                  sizeof errbuf);
        printf ("  transport: %s",
                en > 0 ? errbuf : "erreur inconnue\n");
        return;
      }
    size_t show = blen < FETCH_PREVIEW ? blen : FETCH_PREVIEW;
    printf ("  page: %zu octets (aperçu %zu) — complète dans "
            FETCH_MOUNT "/content\n", blen, show);
    fwrite (body, 1, show, stdout);
    printf ("\n");
    free (body);
}

/* --- /learn: store fetched pages as training elements in /db -------- */


void db_store_and_report (const char *rec);

void
cmd_learn (const char *arg)
{
    /* URLs: explicit arguments, else the urls node of the last request. */
    char urls[8192];
    if (arg != NULL && *arg != '\0')
      {
        size_t n = 0;
        for (const char *p = arg; *p != '\0' && n + 2 < sizeof urls; p++)
            urls[n++] = (*p == ' ') ? '\n' : *p;
        urls[n] = '\0';
      }
    else
      {
        narrate ("read", INF_NODE_URLS);
        if (read_node (INF_NODE_URLS, urls, sizeof urls) < 0)
            urls[0] = '\0';
      }
    if (urls[0] == '\0')
      {
        printf ("  usage: /learn [URL ...] — ou soumettez d'abord un prompt "
                "contenant des URL (/submit)\n");
        return;
      }

    for (char *line = strtok (urls, "\n"); line != NULL;
         line = strtok (NULL, "\n"))
      {
        while (*line == ' ' || *line == '\t')
            line++;
        char *e = line + strlen (line);
        while (e > line && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'))
            *--e = '\0';
        if (*line == '\0')
            continue;
        inf_url_trim (line);
        if (!inf_url_valid (line))
          {
            printf ("  URL refusée: %s\n", line);
            continue;
          }
        long status;
        char *body;
        size_t blen;
        if (fetch_url (line, &status, &body, &blen) != 0)
            continue;
        print_http_status (status);
        if (status < 200 || status >= 300)
          {
            free (body);
            continue;
          }
        char text[262144];
        inf_html_to_text (text, sizeof text, body);
        free (body);
        char sum[65];
        inf_sha256_hex (sum, (const unsigned char *) text, strlen (text));
        char rec[300000];
        inf_training_record (rec, sizeof rec, line, status, text, sum);

        db_store_and_report (rec);
        training_cache_append (rec);
      }
}

/* --- /crawl: systematic same-host exploration (BFS) ------------------ */

/* extract href/src links from HTML BODY, resolve against BASE, keep only
 * same-host http(s) links; append to OUT (dedup). Returns count added. */
static size_t
crawl_extract_links (const char *body, const char *base, char out[][2048],
                     size_t maxout, size_t *nout)
{
    char bscheme[8], bhost[256];
    if (!inf_url_host (base, bhost, sizeof bhost))
        return 0;
    snprintf (bscheme, sizeof bscheme, "%.7s",
              strncmp (base, "https", 5) == 0 ? "https" : "http");
    size_t added = 0;
    /* single pass over both attributes */
    const char *p = body;
    while (*p != '\0' && *nout + added < maxout)
      {
        const char *h = strcasestr (p, "href=");
        const char *c = strcasestr (p, "src=");
        const char *a;
        if (h == NULL) a = c;
        else if (c == NULL) a = h;
        else a = h < c ? h : c;
        if (a == NULL)
            break;
        p = a + 5;
        char q = *p;
        if (q != '"' && q != '\'')
          {
            /* unquoted value */
            char val[2048];
            size_t vl = 0;
            while (*p != '\0' && *p != ' ' && *p != '>' && *p != '\t'
                   && vl + 1 < sizeof val)
                val[vl++] = *p++;
            val[vl] = '\0';
            p = val + vl; /* not used; advance below */
            /* re-advance p past the value */
            p = a + 5;
            while (*p != '\0' && *p != ' ' && *p != '>' && *p != '\t')
                p++;
            /* resolve val */
            if (val[0] != '\0')
              {
                char abs[2048];
                if (strncmp (val, "http://", 7) == 0
                    || strncmp (val, "https://", 8) == 0)
                    snprintf (abs, sizeof abs, "%s", val);
                else if (val[0] == '/')
                    snprintf (abs, sizeof abs, "%s://%s%s", bscheme, bhost, val);
                else
                  {
                    const char *sl = strrchr (base, '/');
                    if (sl != NULL && sl > base + 8)
                        snprintf (abs, sizeof abs, "%.*s/%s",
                                  (int) (sl - base), base, val);
                    else
                        snprintf (abs, sizeof abs, "%s://%s/%s",
                                  bscheme, bhost, val);
                  }
                /* strip fragment */
                char *frag = strchr (abs, '#');
                if (frag != NULL)
                    *frag = '\0';
                char ah[256];
                if (inf_url_host (abs, ah, sizeof ah)
                    && strcasecmp (ah, bhost) == 0)
                  {
                    size_t i;
                    for (i = 0; i < *nout; i++)
                        if (strcmp (out[i], abs) == 0)
                            break;
                    if (i == *nout && *nout < maxout)
                      {
                        snprintf (out[*nout], 2048, "%s", abs);
                        (*nout)++;
                        added++;
                      }
                  }
              }
          }
        else
          {
            p++;
            char val[2048];
            size_t vl = 0;
            while (*p != '\0' && *p != q && vl + 1 < sizeof val)
                val[vl++] = *p++;
            val[vl] = '\0';
            if (*p == q)
                p++;
            if (val[0] != '\0'
                && strncmp (val, "javascript:", 11) != 0
                && strncmp (val, "mailto:", 7) != 0
                && val[0] != '#')
              {
                char abs[2048];
                if (strncmp (val, "http://", 7) == 0
                    || strncmp (val, "https://", 8) == 0)
                    snprintf (abs, sizeof abs, "%s", val);
                else if (val[0] == '/')
                    snprintf (abs, sizeof abs, "%s://%s%s", bscheme, bhost, val);
                else
                  {
                    const char *sl = strrchr (base, '/');
                    if (sl != NULL && sl > base + 8)
                        snprintf (abs, sizeof abs, "%.*s/%s",
                                  (int) (sl - base), base, val);
                    else
                        snprintf (abs, sizeof abs, "%s://%s/%s",
                                  bscheme, bhost, val);
                  }
                char *frag = strchr (abs, '#');
                if (frag != NULL)
                    *frag = '\0';
                char ah[256];
                if (inf_url_host (abs, ah, sizeof ah)
                    && strcasecmp (ah, bhost) == 0)
                  {
                    size_t i;
                    for (i = 0; i < *nout; i++)
                        if (strcmp (out[i], abs) == 0)
                            break;
                    if (i == *nout && *nout < maxout)
                      {
                        snprintf (out[*nout], 2048, "%s", abs);
                        (*nout)++;
                        added++;
                      }
                  }
              }
          }
      }
    return added;
}

void
cmd_crawl (const char *arg)
{
    char url[2048] = "";
    int depth = 2;
    size_t maxpages = 25;
    if (arg != NULL)
      {
        char tmp[4096];
        snprintf (tmp, sizeof tmp, "%s", arg);
        char *sp = strchr (tmp, ' ');
        if (sp != NULL)
          {
            *sp = '\0';
            char *rest = sp + 1;
            char *tok = strtok (rest, " ");
            int ti = 0;
            while (tok != NULL)
              {
                if (ti == 0) depth = atoi (tok);
                else maxpages = (size_t) strtoul (tok, NULL, 10);
                ti++;
                tok = strtok (NULL, " ");
              }
          }
        snprintf (url, sizeof url, "%s", tmp);
      }
    inf_url_trim (url);
    if (!inf_url_valid (url))
      {
        printf ("  usage: /crawl URL [depth=2] [max=25]\n");
        return;
      }
    if (depth < 1) depth = 1;
    if (depth > 5) depth = 5;
    if (maxpages < 1) maxpages = 1;
    if (maxpages > 200) maxpages = 200;

    static char queue[256][2048];
    static int qdepth[256];
    size_t nq = 0;
    snprintf (queue[nq], 2048, "%s", url);
    qdepth[nq] = 0;
    nq++;
    size_t visited = 0;
    printf ("  crawl: %s (depth %d, max %zu pages)\n", url, depth, maxpages);
    while (nq > 0 && visited < maxpages)
      {
        char cur[2048];
        int cd;
        /* pop front */
        snprintf (cur, sizeof cur, "%s", queue[0]);
        cd = qdepth[0];
        memmove (queue, queue + 1, (nq - 1) * sizeof queue[0]);
        memmove (qdepth, qdepth + 1, (nq - 1) * sizeof qdepth[0]);
        nq--;
        /* dedup against visited: linear scan is fine at this scale */
        /* (visited tracked via a static list) */
        static char seen[256][2048];
        size_t ns = visited;
        size_t i;
        for (i = 0; i < ns; i++)
            if (strcmp (seen[i], cur) == 0)
                break;
        if (i < ns)
            continue;
        if (visited < 256)
          {
            snprintf (seen[visited], 2048, "%s", cur);
          }
        visited++;

        long status;
        char *body;
        size_t blen;
        printf ("  [%zu/%zu] (d%d) %s\n", visited, maxpages, cd, cur);
        if (fetch_url (cur, &status, &body, &blen) != 0)
            continue;
        print_http_status (status);
        if (status < 200 || status >= 300)
          {
            free (body);
            continue;
          }
        char text[262144];
        inf_html_to_text (text, sizeof text, body);
        char sum[65];
        inf_sha256_hex (sum, (const unsigned char *) text, strlen (text));
        char rec[300000];
        inf_training_record (rec, sizeof rec, cur, status, text, sum);
        db_store_and_report (rec);
        training_cache_append (rec);

        /* enqueue same-host links */
        if (cd < depth && nq < 250)
          {
            size_t nout = nq;
            size_t added = crawl_extract_links (body, cur, queue, 256, &nout);
            for (size_t k = nq; k < nout; k++)
                qdepth[k] = cd + 1;
            nq = nout;
            (void) added;
          }
        free (body);
      }
    printf ("  crawl terminé : %zu page(s) explorée(s)\n", visited);
}

/* Write one training record to the db mount root and print the
 * (highlighted) answer: inserted green, duplicate yellow, error red. */
void
db_store_and_report (const char *rec)
{
    if (inf_client_color ())
        printf ("\033[2m\u2192 write %s\033[0m\n", g_db);
    else
        printf ("\u2192 write %s\n", g_db);
    if (write_root_line (g_db, rec, strlen (rec)) != 0)
      {
        printf ("  /db injoignable (%s) — montez db-translator :\n"
                "    settrans -a /db db-translator --conninfo \"dbname=gnuai\"\n",
                strerror (errno));
        return;
      }
    char resp[2048];
    if (inf_client_color ())
        printf ("\033[2m\u2192 read %s\033[0m\n", g_db);
    else
        printf ("\u2192 read %s\n", g_db);
    if (read_root (g_db, resp, sizeof resp) < 0)
        printf ("  pas de réponse de %s\n", g_db);
    else
      {
        resp[strcspn (resp, "\r\n")] = '\0';
        const char *a = "";
        if (inf_client_color ())
            a = strstr (resp, "duplicate") != NULL ? "\033[33m"
              : strstr (resp, "error") != NULL ? "\033[1;31m"
              : "\033[32m";
        char hl[8192];
        inf_json_highlight (hl, sizeof hl, resp, inf_client_color ());
        if (*a)
            printf ("  db: %s%s\033[0m\n", a, hl);
        else
            printf ("  db: %s\n", hl);
      }
}

/* /conversation — phase 5.1: multi-turn conversation between the /llm
 * instances, driven by the orchestrator ({"command": "conversation"}).
 * The transcript is archived in /db as conversation://run-N by the
 * orchestrator; here we submit and display the answer. */
void
cmd_conversation (const char *arg)
{
    long rounds = 4;

    if (arg != NULL && *arg != '\0')
      {
        char *end = NULL;
        long v = strtol (arg, &end, 10);

        if (end == arg || v < 1 || v > 64)
          {
            printf ("  usage: /conversation [rounds 1..64] — 4 par défaut\n");
            return;
          }
        rounds = v;
      }
    char cmd[512];

    /* The descriptor is nested under "run" (frozen command shape:
     * a bare descriptor key would rewind and swallow the command). */
    snprintf (cmd, sizeof cmd,
              "{\"command\": \"conversation\", \"rounds\": %ld, "
              "\"run\": {\"instances\": 4, \"topologies\": [\"4,4,2\"], "
              "\"input\": [0.5, 0.25, 0.75, 0.1], \"aggregate\": \"mean\"}}",
              rounds);
    static char resp[INF_JSON_MAX * 4];
    ssize_t n;

    narrate_path ("write", g_orch);
    n = orch_command (cmd, resp, sizeof resp);
    if (n < 0)
      {
        printf ("  orchestrateur injoignable: %s non monté ?\n"
                "  settrans -a %s orchestrator-translator ...\n",
                g_orch, g_orch);
        return;
      }
    narrate_path ("read", g_orch);
    resp[n] = '\0';
    resp[strcspn (resp, "\r\n")] = '\0';
    char hl[INF_JSON_MAX * 4];

    inf_json_highlight (hl, sizeof hl, resp, inf_client_color ());
    printf ("  conversation (%ld tour%s) : %s\n", rounds,
            rounds > 1 ? "s" : "", hl);
    double run_id = 0;

    if (inf_json_num_field (resp, "run_id", &run_id) == 0 && run_id > 0)
      printf ("  run #%.0f — transcription archivée dans /db "
              "(conversation://run-%.0f)\n", run_id, run_id);
    double failed = 0;

    if (inf_json_num_field (resp, "failed_round", &failed) == 0 && failed > 0)
      printf ("  échec au tour %.0f\n", failed);
}

/* /stats - real-time CPU/memory/IO display: redraw every second,
   any key leaves the monitor. */
/* stats_llm_fleet — probe /llm1..32 and report each mounted neuron's
 * topology and weight count (dense Weights:, or logical + nnz for a
 * sparse v3 model), plus fleet totals.  Pure reads: an unmounted or
 * silent node is simply skipped. */
static void
stats_llm_fleet (void)
{
    unsigned long long total_weights = 0;
    int mounted = 0;

    printf ("LLM  : flotte /llm1..32\n");
    for (int i = 1; i <= 32; i++)
      {
        char node[16], probe[8192];

        snprintf (node, sizeof node, "/llm%d", i);
        if (read_root (node, probe, sizeof probe) <= 0
            || strstr (probe, "Neuron") == NULL)
          continue;
        mounted++;
        /* topology line: "Network: 3 layers, 10, 20, 5 (sparse v3, ...)" */
        const char *net = strstr (probe, "Network:");
        /* weights line: "Memory: ... Weights: 1001000000000" */
        const char *wline = strstr (probe, "Weights:");
        unsigned long long w = 0;
        int nnz = -1;

        if (wline != NULL)
            w = strtoull (wline + 8, NULL, 10);
        {
            const char *sp = strstr (probe, "nnz=");

            if (sp != NULL)
                nnz = atoi (sp + 4);
        }
        total_weights += w;
        {
            char topline[256];
            size_t tl = 0;

            if (net != NULL)
              {
                net += 9;
                while (net[tl] != '\0' && net[tl] != '\n'
                       && tl + 1 < sizeof topline)
                  {
                    topline[tl] = net[tl];
                    tl++;
                  }
              }
            topline[tl] = '\0';
            printf ("  %-6s poids=%llu%s  %s\n", node, w,
                    nnz >= 0 ? " (sparsique, nnz materialises)" : "",
                    tl > 0 ? topline : "?");
        }
      }
    printf ("LLM  : %d neurone(s) monté(s), %llu poids au total\n",
            mounted, total_weights);
}

void
cmd_stats (void)
{
    char buf[2048];
    bool color = inf_client_color ();
    if (color)
        printf ("\033[2J\033[H");           /* clear + home */
    for (;;)
      {
        inf_client_stats (buf, sizeof buf);
        if (color)
            printf ("\033[H");              /* home, redraw in place */
        printf ("inference - /stats (une touche pour quitter)\n%s", buf);
        /* Data-center block (phase 5.1): live /orchestrate status —
         * fleet online, node count, queue length, current run. */
        {
            static char st[INF_JSON_MAX];

            if (orch_command ("{\"command\": \"status\"}", st, sizeof st) >= 0)
              {
                char state[64] = "";

                if (inf_json_str_field (st, "state", state, sizeof state) == 0)
                  {
                    double rid = 0, online = 0, nodes = 0, qlen = 0;

                    (void) inf_json_num_field (st, "run_id", &rid);
                    (void) inf_json_num_field (st, "online", &online);
                    (void) inf_json_num_field (st, "nodes", &nodes);
                    (void) inf_json_num_field (st, "queue_len", &qlen);
                    printf ("DC   : run #%.0f, état=%s, nœuds=%.0f, "
                            "flotte online=%.0f, file=%d\n",
                            rid, state, nodes, online, (int) qlen);
                  }
              }
          }
        stats_llm_fleet ();
        fflush (stdout);
        fd_set fds;
        FD_ZERO (&fds);
        FD_SET (STDIN_FILENO, &fds);
        struct timeval tv = { 1, 0 };
        if (select (STDIN_FILENO + 1, &fds, nullptr, nullptr, &tv) > 0)
          {
            char c;
            if (read (STDIN_FILENO, &c, 1) <= 0)
                break;
            break;                          /* any key leaves */
          }
      }
    if (color)
        printf ("\033[2J\033[H");
    printf ("\n");
}

void
cmd_help (void)
{
    printf ("  Commandes (une ligne commençant par '/') :\n");
    for (size_t i = 0; i < inf_actions_count; i++)
        printf ("    %-8s %s\n", inf_actions[i].command,
                inf_actions[i].help);
    printf ("  Workflow GTD — délégué à ~/launch_inference.py (workspace ~/workspace,\n");
    printf ("  base ~/db/workspace.json) :\n");
    printf ("    /inbox <texte...>        capture GTD dans ~/workspace/inbox/<horodatage>.md\n");
    printf ("                             ex. /inbox appeler le dentiste mardi\n");
    printf ("    /inbox list              liste les éléments en attente de traitement\n");
    printf ("    /cache [status]         état du cache d'entraînement local\n");
    printf ("    /cache clear             vider le cache d'entraînement local\n");
    printf ("    /projet <nom> <desc...>  crée ~/workspace/projets/<nom>/README.md\n");
    printf ("                             (résultat attendu + prochaine action vierge)\n");
    printf ("                             ex. /projet site-web refonte vitrine avant juin\n");
    printf ("    /casquette <nom> <desc…> crée ~/workspace/casquettes/<nom>/README.md\n");
    printf ("                             (rôle/contexte GTD)\n");
    printf ("                             ex. /casquette mentor accompagner 2 contributeurs\n");
    printf ("    /url <url> [branche]     télécharge une page, extrait le texte et le\n");
    printf ("                             stocke dans ~/db + ~/workspace/<branche>/\n");
    printf ("                             branches: inbox projets casquettes contexte\n");
    printf ("                             developpement-personnel (défaut: contexte)\n");
    printf ("    /auto                    ingère toutes les URL de ~/db/urls.txt\n");
    printf ("                             (1 URL/ligne, '#' = commentaire, 'url|branche')\n");
    printf ("    /db put [table] <titre> <contenu...>  insert dans /db via le db-translator\n");
    printf ("                             (PostgreSQL). Défaut: table feedback\n");
    printf ("                             (prompt=titre, response=contenu,\n");
    printf ("                              rating=good, source_url=cli://db-put).\n");
    printf ("                             ex. /db put \"ma note\" \"contenu…\"\n");
    printf ("    /db get [table]          lit une table via /db (défaut: feedback, limit 200)\n");
    printf ("  Note: sans argument, /inbox /projet /casquette /url affichent l'aide\n");
    printf ("  de launch_inference.py.\n");
    printf ("  Tâches de /task :");
    for (int t = 0; t <= INF_TASK_CUSTOM; t++)
        printf (" %s", inf_task_name ((enum inf_task) t));
    printf (" auto\n");
    printf ("  Édition de ligne : DEL efface le dernier caractère, "
            "Tab complète\n    (commande ou tâche), '\\' en tête de ligne "
            "échappe le '/' (texte libre).\n");
    printf ("  Nœuds POSIX du translator monté :");
    const char *const *nodes = inf_fs_nodes ();
    for (size_t i = 0; i < inf_fs_node_count (); i++)
        printf (" %s", nodes[i]);
    printf ("\n");
    printf ("  Le prompt soumis est écrit dans <montage>/prompt ; la "
            "requête JSON\n    se lit dans <montage>/request.\n");
    printf ("  Coloration syntaxique (URLs, JSON) sur terminal ; NO_COLOR "
            "la désactive,\n    aucune séquence ANSI ne fuit vers un "
            "non-TTY.\n");
}

void
cmd_task (const char *arg)
{
    enum inf_task t;
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage: /task TÂCHE (summarize|translate|answer|classify|"
                "custom|auto)\n");
        return;
      }
    if (strcmp (arg, "auto") == 0)
      {
        narrate ("write", INF_NODE_TASK);
        if (write_node (INF_NODE_TASK, arg, strlen (arg)) != 0)
            printf ("  écriture refusée: %s\n", strerror (errno));
        else
            printf ("  détection automatique rétablie (/task auto)\n");
        return;
      }
    if (!inf_task_from_name (arg, strlen (arg), &t))
      {
        printf ("  tâche inconnue: %s (summarize|translate|answer|classify|"
                "custom|auto)\n", arg);
        return;
      }
    narrate ("write", INF_NODE_TASK);
    if (write_node (INF_NODE_TASK, arg, strlen (arg)) != 0)
        printf ("  écriture refusée: %s\n", strerror (errno));
    else
        printf ("  tâche forcée: %s\n", inf_task_name (t));
}

void
cmd_submit (void)
{
    if (g_blen == 0)
      {
        printf ("  rien à soumettre (le buffer est vide)\n");
        return;
      }
    narrate ("write", INF_NODE_PROMPT);
    if (write_node (INF_NODE_PROMPT, g_buf, g_blen) != 0)
      {
        printf ("  écriture refusée: %s\n", strerror (errno));
        return;
      }

    /* Explain the request (pure core on the submitted buffer), then
     * show what the translator actually rendered. */
    struct inf_request req;
    req.prompt = g_buf;
    size_t nurls = inf_parse_prompt (g_buf, &req);
    printf ("  requête soumise: tâche=%s, %zu URL(s)\n",
            inf_task_name (req.task), nurls);

    /* Phase 3: spinner while the translator processes the prompt
     * (poll /inference/status until it leaves its previous state,
     * at most ~10 s), then an atomic highlighted redraw. */
    char before[256] = "";
    (void) read_node (INF_NODE_STATUS, before, sizeof before);
    before[strcspn (before, "\r\n")] = '\0';
    static const char frames[] = "|/-\\";
    printf ("  traitement ");
    fflush (stdout);
    for (int i = 0; i < 100; i++)
      {
        char val[256];
        if (read_node (INF_NODE_STATUS, val, sizeof val) >= 0)
          {
            val[strcspn (val, "\r\n")] = '\0';
            if (strcmp (val, before) != 0)
                break;
          }
        printf ("\r  traitement %c ", frames[i % 4]);
        fflush (stdout);
        usleep (100 * 1000);
      }
    printf ("\r                    \r");
    fflush (stdout);

    char reqjson[INF_JSON_MAX];
    narrate ("read", INF_NODE_REQUEST);
    if (read_node (INF_NODE_REQUEST, reqjson, sizeof reqjson) < 0)
        printf ("  request illisible avant soumission\n");
    else
      {
        char hl[INF_JSON_MAX * 4];
        inf_json_highlight (hl, sizeof hl, reqjson, inf_client_color ());
        printf ("  request: %s\n", hl);
      }

    print_status_node ();

    /* Also display the anchored answer (training cache) of the submitted
     * prompt — like /reply: in host one-shot mode, /submit is the entry
     * point, the user expects their answer, not just the "parsed"
     * status. */
    if (g_blen > 0)
        cmd_reply (g_buf);

    /* chaining: the submitted prompt becomes the previous one */
    if (g_blen > 0)
        inf_prev_set (g_buf);

    g_blen = 0;
    g_buf[0] = '\0';
}

void
cmd_editor (void)
{
    char tmpl[] = "/tmp/inf-editor-XXXXXX";
    int fd = mkstemp (tmpl);
    if (fd < 0)
      {
        printf ("  impossible de créer le fichier temporaire: %s\n",
                strerror (errno));
        return;
    }
    if (write (fd, g_buf, g_blen) != (ssize_t) g_blen)
        {
            /* non-fatal: the editor starts with an empty file */
        }
    close (fd);

    const char *editor = inf_client_editor ();
    narrate_path ("write", tmpl);   /* local file, outside the mount */            /* the buffer goes to the editor */
    /* $VISUAL/$EDITOR are environment-controlled: quote BOTH words of
     * the sh -c command line so a crafted editor string (quotes, $(...),
     * backticks, ;) can never break out of its shell word. */
    char qeditor[2200];
    char qtmp[64];
    shell_quote (qeditor, sizeof qeditor, editor);
    shell_quote (qtmp, sizeof qtmp, tmpl);
    char cmd[4400];
    int cmdlen = snprintf (cmd, sizeof cmd, "%s %s", qeditor, qtmp);
    if (cmdlen < 0 || (size_t) cmdlen >= sizeof cmd)
      {
        printf ("  éditeur indisponible (commande trop longue)\n");
        unlink (tmpl);
        return;
      }
    if (!isatty (STDIN_FILENO))
      {
        /* Batch/piped mode: the client has no TTY on stdin. Try
         * /dev/tty for the editor; otherwise give up cleanly. */
        int t = open ("/dev/tty", O_RDWR);
        if (t < 0)
          {
            printf ("  /editor nécessite un terminal interactif "
                    "(pas de TTY disponible en mode batch)\n"
                    "  utilisez /submit pour valider le buffer courant\n");
            unlink (tmpl);
            return;
          }
        close (t);
      }
    pid_t pid = fork ();
    if (pid == 0)
      {
        restore_tio ();
        if (!isatty (STDIN_FILENO))
          {
            int t = open ("/dev/tty", O_RDWR);
            if (t >= 0)
              {
                dup2 (t, STDIN_FILENO);
                dup2 (t, STDOUT_FILENO);
                dup2 (t, STDERR_FILENO);
                if (t > 2)
                    close (t);
              }
          }
        execl ("/bin/sh", "sh", "-c", cmd, (char *) NULL);
        _exit (127);
      }
    int wstatus = 0;
    waitpid (pid, &wstatus, 0);
    if (!WIFEXITED (wstatus) || WEXITSTATUS (wstatus) != 0)
      {
        printf ("  éditeur quitté avec un code non nul: buffer inchangé\n");
        unlink (tmpl);
        return;
      }

    narrate_path ("read", tmpl);    /* local file, outside the mount */             /* re-read the buffer (SPEC.md §5) */
    int rfd = open (tmpl, O_RDONLY);
    if (rfd >= 0)
      {
        ssize_t n = read (rfd, g_buf, INF_PROMPT_MAX - 1);
        close (rfd);
        if (n < 0)
            n = 0;
        g_blen = (size_t) n;
        g_buf[g_blen] = '\0';
      }
    unlink (tmpl);
    printf ("  buffer relu (%zu octets)\n", g_blen);
}

/* --- /read-code: read the code of a URL, detect its language -------- */

#define READ_CODE_PREVIEW_CHARS 8000

void
cmd_read_code (const char *arg)
{
    char urlbuf[2048];
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage: /read-code URL (http://... ou https://...)\n");
        return;
      }
    snprintf (urlbuf, sizeof urlbuf, "%s", arg);
    inf_url_trim (urlbuf);
    arg = urlbuf;
    if (!inf_url_valid (arg))
      {
        printf ("  URL invalide: http:// ou https:// suivi d'un hôte requis\n");
        return;
      }
    long status;
    char *body;
    size_t blen;
    if (fetch_url (arg, &status, &body, &blen) != 0)
        return;
    print_http_status (status);
    if (status < 200 || status >= 300)
      {
        free (body);
        return;
      }
    const char *lang = inf_lang_detect (arg, body);
    const char *a = inf_client_color () ? "\033[1;36m" : "";
    const char *r = inf_client_color () ? "\033[0m" : "";
    printf ("  langage détecté: %s%s%s (%zu octets, complet dans "
            FETCH_MOUNT "/content)\n", a, lang, r, blen);

    char preview[READ_CODE_PREVIEW_CHARS + 1];
    size_t pl = blen < READ_CODE_PREVIEW_CHARS ? blen : READ_CODE_PREVIEW_CHARS;
    memcpy (preview, body, pl);
    preview[pl] = '\0';
    free (body);
    char hl[READ_CODE_PREVIEW_CHARS * 4];
    inf_code_highlight (hl, sizeof hl, preview, lang, inf_client_color ());
    fputs (hl, stdout);
    if (pl > 0 && preview[pl - 1] != '\n')
        printf ("\n");
}

/* reindent_code — normalize indentation of a code block so it is
   human-readable: lines after a ':' get +4 spaces, lines starting with
   dedent keywords (return, break, continue, pass, raise) close the
   current block.  Best-effort, in-place into OUT. */
static void
reindent_code (const char *src, char *out, size_t outsz)
{
    /* The stored code is already correctly indented: copy each line
       verbatim (keeping its leading whitespace) and just add the
       two-space display prefix.  Rebuilding indentation from keywords
       mangled Python blocks (e.g. 'return' wrongly dedented). */
    if (outsz == 0) return;
    size_t o = 0;
    const char *p = src;
    while (*p != '\0' && o + 3 < outsz)
      {
        const char *eol = strchr (p, '\n');
        size_t llen = eol != NULL ? (size_t) (eol - p) : strlen (p);
        out[o++] = ' ';
        out[o++] = ' ';
        if (llen > outsz - o - 2) llen = outsz - o - 2;
        memcpy (out + o, p, llen);
        o += llen;
        out[o++] = '\n';
        p = eol != NULL ? eol + 1 : p + llen;
      }
    out[o] = '\0';
}

/* --- /learn-code: /read-code + persist the code into /db ------------- */

/* train_text is defined with /entrainement below; forward-declared so
   /learn-code can route the fetched page through /llm1..N neurons
   before storing {input,output} pairs in /db. */
static size_t train_text (const char *source_url, long http_status,
                          const char *text,
                          char llms[][32], int nllm, unsigned in_size);
/* collect_neurons is defined with /entrainement below too. */
static int collect_neurons (char llms[][32], int *nllm, unsigned *in_size);
/* train_neurons_or_die — auto-mount ephemeral /llm1 when none mounted. */
static void train_neurons_or_die (char llms[][32], int *nllm,
                                  unsigned *in_size);

/* extract_links — collect href="..." URLs from HTML body, same-domain
   only, deduplicated, max MAX_LINKS.  Returns count. */
#define LEARN_MAX_LINKS 20
static int
extract_links (const char *html, const char *base_url,
               char links[][2048], int max)
{
    int n = 0;
    /* Extract the base host for same-domain filtering */
    const char *host_start = strstr (base_url, "://");
    host_start = host_start ? host_start + 3 : base_url;
    char base_host[256];
    size_t hl = 0;
    while (host_start[hl] && host_start[hl] != '/' && host_start[hl] != ':'
           && hl < sizeof base_host - 1)
      { base_host[hl] = host_start[hl]; hl++; }
    base_host[hl] = '\0';

    const char *p = html;
    while ((p = strstr (p, "href=")) != NULL && n < max)
      {
        p += 5;
        char q = *p;
        if (q == '"' || q == '\'') p++;
        const char *start = p;
        while (*p && *p != q && *p != '>' && *p != ' ' && *p != '\n') p++;
        size_t len = (size_t) (p - start);
        if (len == 0 || len >= 2048) continue;
        /* Skip anchors, javascript, mailto */
        if (start[0] == '#' || strncmp (start, "javascript:", 11) == 0
            || strncmp (start, "mailto:", 7) == 0)
          continue;
        char url[2048];
        if (strncmp (start, "http://", 7) == 0
            || strncmp (start, "https://", 8) == 0)
          {
            /* Absolute URL — same domain only */
            snprintf (url, sizeof url, "%.*s", (int) len, start);
            if (strstr (url, base_host) == NULL) continue;
          }
        else if (start[0] == '/')
          {
            /* Root-relative — prepend scheme+host */
            char scheme_host[300];
            snprintf (scheme_host, sizeof scheme_host, "%.*s://%s",
                      (int) (host_start - base_url - 3), base_url, base_host);
            snprintf (url, sizeof url, "%s%.*s", scheme_host,
                      (int) len, start);
          }
        else
          continue;  /* relative — skip for simplicity */

        /* Deduplicate */
        int dup = 0;
        for (int i = 0; i < n; i++)
          if (strcmp (links[i], url) == 0) { dup = 1; break; }
        if (!dup)
          {
            snprintf (links[n], 2048, "%s", url);
            n++;
          }
      }
    return n;
}

void
cmd_learn_code (const char *arg)
{
    char urlbuf[2048];
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage: /learn-code URL [profondeur]\n"
                "    profondeur 0 = page seule, 1 = +liens internes (défaut 0)\n");
        return;
      }
    /* Parse optional depth argument */
    int depth = 0;
    {
        char *sp = strchr (arg, ' ');
        if (sp != NULL)
          {
            depth = atoi (sp + 1);
            if (depth < 0) depth = 0;
            if (depth > 2) depth = 2;
            *sp = '\0';
          }
    }
    snprintf (urlbuf, sizeof urlbuf, "%s", arg);
    inf_url_trim (urlbuf);
    if (!inf_url_valid (urlbuf))
      {
        printf ("  URL invalide: http:// ou https:// suivi d'un hôte requis\n");
        return;
      }

    /* Neuron fleet (auto-mount ephemeral /llm1 if none) */
    static char llms[16][32];
    int nllm = 0;
    unsigned in_size = 0;
    train_neurons_or_die (llms, &nllm, &in_size);
    if (nllm == 0)
        return;

    /* Crawl queue: start with the requested URL */
    char queue[LEARN_MAX_LINKS + 1][2048];
    int nqueue = 0;
    snprintf (queue[nqueue++], 2048, "%s", urlbuf);
    int visited = 0;

    while (visited < nqueue && visited < LEARN_MAX_LINKS + 1)
      {
        char *cur = queue[visited++];
        long status;
        char *body;
        size_t blen;
        printf ("→ fetch %s\n", cur);
        if (fetch_url (cur, &status, &body, &blen) != 0)
            continue;
        print_http_status (status);
        if (status < 200 || status >= 300)
          { free (body); continue; }

        const char *lang = inf_lang_detect (cur, body);
        printf ("  langage détecté: %s (%zu octets)\n", lang, blen);

        /* Convert HTML → readable text (strips tags, keeps content) */
        char text[262144];
        inf_html_to_text (text, sizeof text, body);

        /* Also try to extract a code block */
        char codeblock[65536];
        if (inf_extract_code_block (body, lang, codeblock, sizeof codeblock) == 0
            && codeblock[0] != '\0')
          {
            /* Prefer code block + text */
            char combined[262144];
            snprintf (combined, sizeof combined, "%.60000s\n\n%.190000s", codeblock, text);
            snprintf (text, sizeof text, "%s", combined);
          }

        free (body);
        if (text[0] == '\0')
          { printf ("  page sans texte exploitable\n"); continue; }

        /* Store raw text record */
        char sum[65];
        inf_sha256_hex (sum, (const unsigned char *) text, strlen (text));
        char rec[300000];
        inf_training_record (rec, sizeof rec, cur, status, text, sum);
        db_store_and_report (rec);
        training_cache_append (rec);

        /* Route through neurons → {input, output} pairs in /db */
        printf ("  passage par %d neurone(s) (/llm1..N, entrée %u)...\n",
                nllm, in_size);
        size_t nrec = train_text (cur, status, text, llms, nllm, in_size);
        printf ("  %zu paire(s) {input→output} dans /db pour %s\n",
                nrec, cur);

        /* Crawl: enqueue same-domain links if depth > 0 */
        if (depth > 0 && visited < LEARN_MAX_LINKS)
          {
            /* Re-fetch body for link extraction (we freed it) — or
             * extract links before freeing.  Simpler: extract before. */
          }
      }

    /* If depth > 0, do a second pass extracting links from the first page */
    if (depth > 0)
      {
        long status;
        char *body;
        size_t blen;
        if (fetch_url (urlbuf, &status, &body, &blen) == 0 && status >= 200
            && status < 300)
          {
            char links[LEARN_MAX_LINKS][2048];
            int nlinks = extract_links (body, urlbuf, links, LEARN_MAX_LINKS);
            free (body);
            printf ("→ %d lien(s) interne(s) trouvé(s), profondeur %d\n",
                    nlinks, depth);
            for (int i = 0; i < nlinks && i < depth * 5; i++)
              {
                long st2;
                char *b2;
                size_t bl2;
                printf ("→ fetch %s\n", links[i]);
                if (fetch_url (links[i], &st2, &b2, &bl2) != 0) continue;
                if (st2 < 200 || st2 >= 300) { free (b2); continue; }
                char t2[262144];
                inf_html_to_text (t2, sizeof t2, b2);
                char cb2[65536];
                if (inf_extract_code_block (b2, "text", cb2, sizeof cb2) == 0
                    && cb2[0] != '\0')
                  {
                    char comb[262144];
                    snprintf (comb, sizeof comb, "%.60000s\n\n%.190000s", cb2, t2);
                    snprintf (t2, sizeof t2, "%s", comb);
                  }
                free (b2);
                if (t2[0] == '\0') continue;
                char s2[65];
                inf_sha256_hex (s2, (const unsigned char *) t2, strlen (t2));
                char r2[300000];
                inf_training_record (r2, sizeof r2, links[i], st2, t2, s2);
                db_store_and_report (r2);
                training_cache_append (r2);
                size_t nr = train_text (links[i], st2, t2, llms, nllm, in_size);
                printf ("  %zu paire(s) dans /db pour %s\n", nr, links[i]);
              }
          }
      }
}

/* Append one training record line to the local NDJSON cache that
 * /reply searches (best effort). */
int
training_cache_append (const char *rec)
{
    if (g_training_cache == NULL || g_training_cache[0] == '\0')
        return -1;
    int fd = open (g_training_cache, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0)
        return -1;
    size_t l = strlen (rec);
    bool ok = write (fd, rec, l) == (ssize_t) l && write (fd, "\n", 1) == 1;
    close (fd);
    return ok ? 0 : -1;
}

/* --- /reply: answer from the training data ---------------------------- */

/* collect_neurons is defined with /entrainement below; forward-declared
   here so /reply can reuse the neuron probe (/llm1..N). */
#define REPLY_VEC_MAX 64
static int collect_neurons (char llms[][32], int *nllm, unsigned *in_size);
/* defined with the /db commands below; used by /reply so the training
   records come from /db first, the local cache as fallback. */
static ssize_t db_source (char *buf, size_t bufsz);
/* defined with /entrainement below; used by /good /bad (phase B4). */
static int db_store_rec (const char *rec);
/* defined with /entrainement --from-feedback below; used by the
   model versioning helper (phase E2). */
static ssize_t read_whole_file (const char *path, char *buf, size_t bufsz);
static const char *next_json_object (const char *p, char *obj, size_t objsz);

/* try_extract: when TEXT looks like JSON (object, array, or a fragment
   with "key": boundaries), replace it with the extracted string
   literals.  Returns 1 when TEXT was replaced. */
static int
try_extract (char *text, size_t textsz)
{
    if (text[0] != '{' && text[0] != '[' && strstr (text, "\":") == NULL)
        return 0;
    char ext[65536];
    if (inf_json_strings_extract (text, ext, sizeof ext) == 0
        && ext[0] != '\0')
      {
        snprintf (text, textsz, "%s", ext);
        return 1;
      }
    return 0;
}

/* decode_training_text: presentation decoder for a stored training
   chunk, shared by /reply and /db search.  Pulls the nested text field
   out of a JSON record; when what remains is JSON (a raw .json source
   chunk, possibly still escaped one level), extracts its string
   literals instead of dumping the JSON structure; only then decodes
   leftover escapes in plain text. */
static void
decode_training_text (char *text, size_t textsz)
{
    if (text == NULL || textsz == 0)
        return;
    if (text[0] == '{' || text[0] == '[' || text[0] == '"')
      {
        /* P0-5 (review .opencore 2026-12-22): prefer the "output" TEXT field
         * of {"input":…,"output":…,"kind":…} records.  If "output" is a JSON
         * array (neuron vector), skip it and try "answer"/"text"/"content",
         * then fall back to "input" — never dump the raw JSON object. */
        static const char *fields[] = { "output", "answer", "response",
                                        "text", "content", "value",
                                        "input", NULL };
        for (int i = 0; fields[i] != NULL; i++)
          {
            char sub[65536];
            if (inf_json_str_field (text, fields[i], sub, sizeof sub) == 0
                && sub[0] != '\0' && sub[0] != '[')
              {
                snprintf (text, textsz, "%s", sub);
                break;
              }
          }
      }
    if (try_extract (text, textsz))
        return;
    if (strstr (text, "\\\"") != NULL || strstr (text, "\\\\") != NULL)
      {
        /* still-escaped chunk (JSON-in-JSON): decode one level, retry */
        inf_json_unescape (text);
        if (try_extract (text, textsz))
            return;
        /* P0-5: after unescape, if it became a {…} object again, re-extract */
        if (text[0] == '{')
          {
            char sub[65536];
            if (inf_json_str_field (text, "output", sub, sizeof sub) == 0
                && sub[0] != '\0' && sub[0] != '[')
                snprintf (text, textsz, "%s", sub);
            else if (inf_json_str_field (text, "input", sub, sizeof sub) == 0
                     && sub[0] != '\0')
                snprintf (text, textsz, "%s", sub);
          }
      }
    if (strstr (text, "\\n") != NULL || strstr (text, "\\t") != NULL
        || strstr (text, "\\u") != NULL)
      inf_json_unescape (text);
    /* one JSON-escape level still present (double-stored chunk): drop it */
    if (strstr (text, "\\\\") != NULL || strstr (text, "\\\"") != NULL)
      inf_json_unescape (text);
    /* P0-5 final fallback: if still looks like a JSON object, extract its
     * first string literal so the user never sees raw {"…":…} markup. */
    if (text[0] == '{')
      try_extract (text, textsz);
}

/* Phase B4: the last /reply exchange, rated by /good and /bad and
   re-ingested by /entrainement --from-feedback. */
static char g_last_prompt[8192];
static char g_last_response[262144 + 16];
static char g_last_source[2048];

static void
note_last_reply (const char *prompt, const char *response,
                 const char *source)
{
    snprintf (g_last_prompt, sizeof g_last_prompt, "%s",
              prompt != NULL ? prompt : "");
    snprintf (g_last_response, sizeof g_last_response, "%s",
              response != NULL ? response : "");
    snprintf (g_last_source, sizeof g_last_source, "%s",
              source != NULL ? source : "");
}

static void format_prose (const char *text);

/* unescape_json — decode the JSON escape sequences of a string in-place;
 * thin wrapper over the shared inf_json_unescape (jsonlite.c), which also
 * handles \\b \\f and \\uXXXX. */
static void
unescape_json (char *s)
{
    (void) inf_json_unescape (s);
}

void
cmd_reply (const char *arg)
{
    const char *query = (arg != NULL && *arg != '\0') ? arg : g_buf;
    if (query == NULL || *query == '\0')
      {
        printf ("  usage: /reply [question] — sinon le prompt courant sert de question\n");
        return;
      }
    static char cache[128 * 1024 * 1024];  /* BSS, not stack: the HF cache is ~57 MB */
    ssize_t n = db_source (cache, sizeof cache);
    if (n <= 0)
      {
        printf ("  aucune donnée d'entraînement (/db illisible et cache %s vide)\n"
                "  apprenez d'abord : /learn URL, /entrainement URL, /db sync\n",
                g_training_cache != NULL ? g_training_cache : "?");
        return;
      }

    char best[300000];
    if (inf_training_search (cache, query, best, sizeof best) == 0)
      {
        printf ("  aucune donnée d'entraînement ne correspond à « %s »\n",
                query);
        return;
      }
    char url[2048] = "";
    (void) inf_json_str_field (best, "source_url", url, sizeof url);
    /* /entrainement records carry {"input":..,"output":[..]} as content:
       the neuron output is the reply; plain /learn records reply with
       the stored text. */
    char output[8192] = "";
    char content[262144] = "";
    const char *reply = NULL;
    if (inf_json_str_field (best, "output", output, sizeof output) == 0
        && output[0] != '\0')
        reply = output;
    else if (inf_json_str_field (best, "content", content, sizeof content) == 0)
        reply = content;

    /* Neuron-backed reply: when /llm1..N are mounted, the question plus
       the best matching training excerpt are vectorized and fed to one
       neuron (round-robin); its "Output:" section is the LLM answer and
       the training record is cited as the anchor.  Otherwise fall back
       to the stored text below. */
    {
        char llms[16][32];
        int nllm = 0;
        unsigned in_size = 0;
        if (collect_neurons (llms, &nllm, &in_size) == 0)
          {
            const char *ctx = content[0] != '\0' ? content : output;
            char prompt[8192];
            inf_reply_prompt (prompt, sizeof prompt, query, ctx);
            double vec[REPLY_VEC_MAX];
            size_t vn = inf_text_to_vector (prompt, vec, in_size);
            char incmd[2048];
            inf_vector_command (incmd, sizeof incmd, vec, vn);
            static int turn;
            const char *llm = llms[(turn++) % nllm];
            narrate_path ("write", llm);
            if (write_root (llm, incmd, strlen (incmd)) == 0)
              {
                char out_text[8192];
                narrate_path ("read", llm);
                if (read_root (llm, out_text, sizeof out_text) >= 0)
                  {
                    double vals[REPLY_VEC_MAX];
                    size_t nv = 0;
                    inf_parse_neuron_output (out_text, vals, REPLY_VEC_MAX,
                                             &nv);
                    if (nv > 0)
                      {
                        printf ("  réponse du neurone %s, ancrée sur %s :\n",
                                llm, url[0] != '\0' ? url : "cache local");
                        printf ("  question : %s\n", query);
                        char block[8192];
                        inf_sigmoid_render (block, sizeof block, llm, vals,
                                            nv, inf_client_color ());
                        fputs (block, stdout);
                        char decoded[256];
                        if (inf_vector_to_text (decoded, sizeof decoded,
                                                vals, nv) > 0)
                            printf ("  réponse du LLM (texte décodé) : %s\n",
                                    decoded);
                        /* Also show the anchored text answer: extract the
                           gpt: part of the best matching record's content
                           so the user gets the actual code/text, not just
                           the sigmoid bars. */
                        if (reply != NULL && reply[0] != '\0')
                          {
                            const char *gpt = strstr (reply, "\ngpt:");
                            const char *ans = gpt != NULL ? gpt + 5
                                          : (strstr (reply, "gpt:") != NULL
                                             ? strstr (reply, "gpt:") + 4
                                             : reply);
                            printf ("  💬 réponse textuelle (ancrée) :\n");
                            /* print up to 800 chars, re-indented if code */
                            char abuf[801];
                            size_t al = strlen (ans);
                            if (al > 800) al = 800;
                            memcpy (abuf, ans, al);
                            abuf[al] = '\0';
                            unescape_json (abuf);   /* literal \\n -> real newline */
                            if (strstr (abuf, "def ") || strstr (abuf, "import ")
                                || strstr (abuf, "class ") || strstr (abuf, "```"))
                              {
                                char indented[1601];
                                reindent_code (abuf, indented, sizeof indented);
                                char hl[6408];
                                inf_code_highlight (hl, sizeof hl, indented,
                                                    inf_lang_detect ("", abuf),
                                                    inf_client_color ());
                                printf ("  %s\n", hl);
                              }
                            else
                              printf ("  %s\n", abuf);
                          }
                        note_last_reply (query, out_text, url);
                        return;
                      }
                  }
              }
            printf ("  neurone %s indisponible — repli sur le cache\n", llm);
          }
    }
    /* LLM-like fallback: show the gpt: answer part of the best matching
       record directly (the full code/text), not sentence-extracted. */
    if (reply != NULL && reply[0] != '\0')
      {
        const char *gpt = strstr (reply, "\ngpt:");
        const char *ans = gpt != NULL ? gpt + 5
                          : (strstr (reply, "gpt:") != NULL
                             ? strstr (reply, "gpt:") + 4 : reply);
        char abuf[2001];
        size_t al = strlen (ans);
        if (al > 2000) al = 2000;
        memcpy (abuf, ans, al);
        abuf[al] = '\0';
        unescape_json (abuf);           /* literal \\n -> real newline */
        printf ("  💬 réponse (ancrée sur %s) :\n",
                url[0] != '\0' ? url : "cache local");
        /* separator of 100 dashes between the label and the answer */
        printf ("  ----------------------------------------------------------------------------------------------------\n");
        if (strstr (abuf, "def ") || strstr (abuf, "import ")
            || strstr (abuf, "class ") || strstr (abuf, "```"))
          {
            char indented[4001];
            reindent_code (abuf, indented, sizeof indented);
            char hl[16008];
            inf_code_highlight (hl, sizeof hl, indented,
                                inf_lang_detect ("", abuf),
                                inf_client_color ());
            printf ("  %s\n", hl);
          }
        else if (abuf[0] == '{')
          {
            /* training JSON: title + body formatted into paragraphs */
            char titre[512] = "", corps[2001];
            if (inf_json_str_field (abuf, "instruction", titre,
                                    sizeof titre) == 0
                || inf_json_str_field (abuf, "INSTRUCTION", titre,
                                      sizeof titre) == 0)
                if (titre[0] != '\0')
                    printf ("  # %s\n\n", titre);
            if (inf_json_str_field (abuf, "output", corps, sizeof corps) != 0
                && inf_json_str_field (abuf, "response", corps,
                                      sizeof corps) != 0
                && inf_json_str_field (abuf, "RESPONSE", corps,
                                      sizeof corps) != 0)
              {
                static const char *keys[] =
                  { "\"RESPONSE\": \"", "\"response\": \"", "\"output\": \"" };
                const char *k = NULL;
                size_t klen = 0;
                for (int i = 0; i < 3 && k == NULL; i++)
                  {
                    k = strstr (abuf, keys[i]);
                    klen = strlen (keys[i]);
                  }
                if (k != NULL)
                  {
                    k += klen;
                    size_t n = 0;
                    while (k[n] != '\0' && !(k[n] == '"' && k[n+1] == '}')
                           && n + 1 < sizeof corps)
                      {
                        corps[n] = k[n];
                        n++;
                      }
                    corps[n] = '\0';
                  }
                else
                    snprintf (corps, sizeof corps, "%s", abuf);
              }
            unescape_json (titre);
            unescape_json (titre);
            unescape_json (corps);
            unescape_json (corps);
            format_prose (corps);
          }
        else
          format_prose (abuf);
        note_last_reply (query, abuf, url);
        return;
      }
    char answer[4096];
    if (inf_training_answer (cache, query, answer, sizeof answer, 3) > 0)
      {
        unescape_json (answer);        /* literal \\n -> real newline */
        printf ("  réponse (ancrée sur %s) : %s\n",
                url[0] != '\0' ? url : "cache local", answer);
        note_last_reply (query, answer, url);
        return;
      }
    printf ("  réponse d'après les données d'entraînement (%s) :\n",
            url[0] != '\0' ? url : "cache local");
    if (reply != NULL)
      {
        /* Presentation: decode_training_text handles JSON-in-JSON content
           (text field of a record, or string literals of a raw JSON
           fragment); then print indented, one line at a time. */
        char text[262144];
        snprintf (text, sizeof text, "%s", reply);
        decode_training_text (text, sizeof text);
        note_last_reply (query, text, url);
        if (text[0] == '{' || text[0] == '[')
          {
            /* training JSON (instruction/output...): title =
               instruction, body = output/response, wrapped paragraphs. */
            char titre[512] = "", corps[262144];
            int have = inf_json_str_field (text, "instruction", titre,
                                           sizeof titre);
            if (have != 0)
                have = inf_json_str_field (text, "INSTRUCTION", titre,
                                           sizeof titre);
            if (inf_json_str_field (text, "output", corps, sizeof corps) != 0
                && inf_json_str_field (text, "response", corps,
                                      sizeof corps) != 0
                && inf_json_str_field (text, "RESPONSE", corps,
                                      sizeof corps) != 0)
              {
                /* fallback: textual extraction if the JSON is malformed */
                static const char *keys[] =
                  { "\"RESPONSE\": \"", "\"response\": \"", "\"output\": \"" };
                const char *k = NULL;
                size_t klen = 0;
                for (int i = 0; i < 3 && k == NULL; i++)
                  {
                    k = strstr (text, keys[i]);
                    klen = strlen (keys[i]);
                  }
                if (k != NULL)
                  {
                    k += klen;
                    size_t n = 0;
                    while (k[n] != '\0' && !(k[n] == '"' && k[n+1] == '}')
                           && n + 1 < sizeof corps)
                      {
                        corps[n] = k[n];
                        n++;
                      }
                    corps[n] = '\0';
                  }
                else
                    snprintf (corps, sizeof corps, "%s", text);
              }
            unescape_json (titre);
            unescape_json (titre);
            unescape_json (corps);
            unescape_json (corps);
            if (titre[0] != '\0')
                printf ("  # %s\n\n", titre);
            format_prose (corps);
          }
        else
          {
            format_prose (text);
          }
        return;
      }
    printf ("  aucune donnée d'entraînement ne répond à « %s »\n", query);
}

/* format_prose — display a text in paragraphs: empty lines = paragraph
 * break, line wrap at ~100 columns, 2-space indent. */
static void
format_prose (const char *text)
{
    const char *p = text;
    int col = 2;
    printf ("  ");
    while (*p != '\0')
      {
        if (*p == '\n')
          {
            if (p[1] == '\n' || p[1] == '\r')
              {
                printf ("\n\n  ");
                col = 2;
                while (*p == '\n' || *p == '\r')
                    p++;
                continue;
              }
            printf ("\n  ");
            col = 2;
            p++;
            continue;
          }
        if (col >= 100 && (*p == ' ' || *p == '\t'))
          {
            printf ("\n  ");
            col = 2;
            while (*p == ' ' || *p == '\t')
                p++;
            continue;
          }
        putchar (*p);
        col++;
        p++;
      }
    printf ("\n");
}

/* --- /good /bad: rate the last /reply (phase B4) ----------------------- */

/* json_escape_into — minimal JSON string escaper (quotes, backslash,
   control chars); returns the length written. */
static size_t
json_escape_into (char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    for (const char *p = src; *p != '\0' && n + 7 < cap; p++)
      {
        if (*p == '"' || *p == '\\')
          {
            dst[n++] = '\\';
            dst[n++] = *p;
          }
        else if ((unsigned char) *p < 0x20)
          n += (size_t) snprintf (dst + n, cap - n, "\\u%04x",
                                  (unsigned) *p);
        else
          dst[n++] = *p;
      }
    dst[n] = '\0';
    return n;
}

void
cmd_feedback (const char *rating)
{
    if (g_last_prompt[0] == '\0' && g_last_response[0] == '\0')
      {
        printf ("  rien à noter : faites d'abord /reply [question]\n");
        return;
      }
    char ep[16384], er[280 * 1024], es[4096];
    json_escape_into (ep, sizeof ep, g_last_prompt);
    json_escape_into (er, sizeof er, g_last_response);
    json_escape_into (es, sizeof es, g_last_source);
    char rec[320 * 1024];

    snprintf (rec, sizeof rec,
              "{\"table\": \"feedback\", \"row\": {\"prompt\": \"%s\", "
              "\"response\": \"%s\", \"rating\": \"%s\", \"source_url\": "
              "\"%s\"}}",
              ep, er, rating, es);
    /* db_store_rec is defined with /entrainement below; forward-
       declared next to db_source. */
    int st = db_store_rec (rec);
    if (st < 0)
        printf ("  ⚠ /db illisible : le feedback « %s » n'a pas été "
                "persisté\n", rating);
    else
        printf ("  feedback « %s » enregistré dans /db (table feedback, "
                "id=%s)\n", rating, st == 0 ? "doublon" : "ok");
}

/* --- /code: produce a code snippet from the training data -------------- */

/* block_trivial: a fenced block that is only a placeholder ("# Your
   code here", "...", "TODO") is not an answer. */
static int
block_trivial (const char *block)
{
    size_t n = 0;
    for (const char *p = block; *p != '\0'; p++)
        if (*p != ' ' && *p != '\n' && *p != '\t' && *p != '\r')
            n++;
    if (n < 10)
        return 1;
    char low[1024];
    size_t l = 0;
    for (const char *p = block; *p != '\0' && l + 1 < sizeof low; p++)
      {
        char c = *p;
        low[l++] = (c >= 'A' && c <= 'Z') ? (char) (c + 32) : c;
      }
    low[l] = '\0';
    if (strstr (low, "your code here") != NULL
        || strstr (low, "your_code_here") != NULL
        || strstr (low, "insert code here") != NULL)
        return 1;
    return 0;
}

/* try_code_hit: does the NDJSON record LINE yield a usable fenced code
   block for LANG (NULL = any language)?  Returns 1 and fills BLOCK and
   URL on success.  A JSON-escaped chunk (jsonl record) is decoded first
   so the block comes out clean; a raw text file is scanned for fences
   before any unescaping, so a \n inside a code string literal survives. */
static int
try_code_hit (const char *line, const char *lang, char *block,
              size_t blocksz, char *url, size_t urlsz)
{
    if (line == NULL || block == NULL || blocksz == 0)
        return 0;
    if (url != NULL && urlsz > 0)
      {
        url[0] = '\0';
        (void) inf_json_str_field (line, "source_url", url, urlsz);
      }
    char output[8192] = "";
    char content[262144] = "";
    const char *reply = NULL;
    if (inf_json_str_field (line, "output", output, sizeof output) == 0
        && output[0] != '\0')
        reply = output;
    else if (inf_json_str_field (line, "content", content, sizeof content) == 0)
        reply = content;
    if (reply == NULL)
        return 0;
    char text[262144];
    /* a backslash-quote or double backslash means the chunk is still
       JSON-escaped */
    int jsonish = strstr (reply, "\\\"") != NULL
        || strstr (reply, "\\\\") != NULL;
    if (jsonish)
      {
        snprintf (text, sizeof text, "%s", reply);
        decode_training_text (text, sizeof text);
        if (inf_extract_code_block (text, lang, block, blocksz) == 0
            && !block_trivial (block))
            return 1;
        if (inf_extract_code_block (reply, lang, block, blocksz) == 0
            && !block_trivial (block))
            return 1;
        return 0;
      }
    if (inf_extract_code_block (reply, lang, block, blocksz) == 0
        && !block_trivial (block))
        return 1;
    snprintf (text, sizeof text, "%s", reply);
    decode_training_text (text, sizeof text);
    if (inf_extract_code_block (text, lang, block, blocksz) == 0
        && !block_trivial (block))
        return 1;
    return 0;
}

void
cmd_code (const char *arg)
{
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage: /code [langage] description — ex. /code c hello world\n");
        return;
      }
    /* optional leading language token: /code c reverse a string */
    static const char *langs[] = { "c", "c++", "cpp", "python", "py",
        "shell", "sh", "bash", "rust", "go", "javascript", "js", "java",
        "sql", "html", NULL };
    char first[32] = "";
    const char *rest = arg;
    size_t fl = 0;
    while (arg[fl] != '\0' && arg[fl] != ' ' && fl + 1 < sizeof first)
      {
        first[fl] = arg[fl];
        fl++;
      }
    first[fl] = '\0';
    const char *lang = NULL;
    if (first[0] != '\0' && arg[fl] == ' ')
      {
        for (int i = 0; langs[i] != NULL; i++)
          if (strcasecmp (first, langs[i]) == 0)
            {
              lang = langs[i];
              rest = arg + fl;
              while (*rest == ' ')
                rest++;
              break;
            }
      }
    char query[2048];
    snprintf (query, sizeof query, "%s%s%s", lang != NULL ? lang : "",
              lang != NULL ? " " : "", rest);
    static char cache[4 * 1024 * 1024];
    if (db_source (cache, sizeof cache) <= 0)
      {
        printf ("  aucune donnée d'entraînement (/db illisible et cache %s vide)\n"
                "  apprenez d'abord : /learn URL, /entrainement URL, /db sync\n",
                g_training_cache != NULL ? g_training_cache : "?");
        return;
      }
    static char hits[512 * 1024];
    size_t nhits = inf_training_search_list (cache, query, hits, sizeof hits,
                                             20);
    if (nhits == 0 && lang != NULL)
        /* retry without the language prefix: /code c hello world ->
           "hello world" */
        nhits = inf_training_search_list (cache, rest, hits, sizeof hits, 20);
    if (nhits == 0)
      {
        printf ("  aucune donnée d'entraînement ne correspond à « %s »\n",
                query);
        return;
      }
    printf ("  code d'après les données d'entraînement pour « %s » :\n",
            query);
    /* pass 1: fences matching LANG; pass 2: any fence */
    static char block[262144];
    for (int pass = 0; pass < 2; pass++)
      {
        const char *want = (pass == 0 || lang == NULL) ? lang : NULL;
        char *save = NULL;
        for (char *line = strtok_r (hits, "\n", &save); line != NULL;
             line = strtok_r (NULL, "\n", &save))
          {
            char url[2048];
            if (try_code_hit (line, want, block, sizeof block, url,
                              sizeof url))
              {
                printf ("  source : %s\n",
                        url[0] != '\0' ? url : "cache local");
                const char *hl_lang = want != NULL ? want
                                  : inf_lang_detect (url, block);
                static char hl[262144 * 4];
                inf_code_highlight (hl, sizeof hl, block, hl_lang,
                                    inf_client_color ());
                fputs (hl, stdout);
                size_t bl = strlen (block);
                if (bl > 0 && block[bl - 1] != '\n')
                    printf ("\n");
                return;
              }
          }
        /* strtok_r consumed hits: restore for pass 2 */
        if (pass == 0)
          {
            /* rebuild hits from the cache (strtok_r zeroed the separators) */
            nhits = inf_training_search_list (cache, query, hits,
                                             sizeof hits, 20);
            if (nhits == 0 && lang != NULL)
                nhits = inf_training_search_list (cache, rest, hits,
                                                  sizeof hits, 20);
          }
      }
    /* no usable fenced block: show the decoded best hit, capped
       (rebuild hits: strtok_r zeroed the separators) */
    inf_training_search_list (cache, query, hits, sizeof hits, 20);
    if (lang != NULL)
        inf_training_search_list (cache, rest, hits, sizeof hits, 20);
    char firstline[300000];
    {
        char *save = NULL;
        char *line = strtok_r (hits, "\n", &save);
        snprintf (firstline, sizeof firstline, "%s",
                  line != NULL ? line : "");
    }
    char url[2048] = "";
    char content[262144] = "";
    const char *reply = firstline;
    char output[8192] = "";
    if (inf_json_str_field (firstline, "output", output, sizeof output) == 0
        && output[0] != '\0')
        reply = output;
    else if (inf_json_str_field (firstline, "content", content,
                                 sizeof content) == 0)
        reply = content;
    char text[262144];
    snprintf (text, sizeof text, "%.*s", (int) (sizeof text - 1), reply);
    decode_training_text (text, sizeof text);
    (void) inf_json_str_field (firstline, "source_url", url, sizeof url);
    printf ("  source : %s (aucun bloc de code, texte décodé) :\n",
            url[0] != '\0' ? url : "cache local");
    size_t rl = strlen (text);
    if (rl > 2000)
        rl = 2000;
    const char *p = text;
    printf ("  ");
    while (*p != '\0' && (size_t) (p - text) < rl)
      {
        if (*p == '\n')
            printf ("\n  ");
        else
            putchar (*p);
        p++;
      }
    printf ("%s\n", rl < strlen (text) ? "…" : "");
}

/* --- /sigmoid: visualize the state of the mounted neurons ------------- */

void
cmd_sigmoid (void)
{
    printf ("  état des neurones (sigmoïde des sorties courantes) :\n");
    int found = 0;
    for (int i = 1; i <= 16; i++)
      {
        char mount[32];
        snprintf (mount, sizeof mount, "/llm%d", i);
        char text[8192];
        narrate_path ("read", mount);
        if (read_root (mount, text, sizeof text) < 0)
            continue;
        double vals[64];
        size_t n = 0;
        inf_parse_neuron_output (text, vals, 64, &n);
        if (n == 0)
            continue;
        found++;
        char block[8192];
        inf_sigmoid_render (block, sizeof block, mount, vals, n,
                            inf_client_color ());
        fputs (block, stdout);
      }
    if (found == 0)
        printf ("  aucun neurone monté (/llm1..N illisibles)\n"
                "  montez-en un : settrans -a /llm1 neuron-translator ...\n");
}

/* --- /entrainement: fill /db through the neuron-translator ------------
   Accepts a page URL (http/https) OR an hf:// URL (bucket/dataset/model):
   the hf:// files are downloaded into a local dir (like /hf sync), then
   every chunk is fed to a neuron before being stored in /db. */

#define TRAIN_MAX_CHUNKS 64
#define TRAIN_CHUNK_MAX  1024
#define TRAIN_VEC_MAX    64

/* neuron_input_size — parse "input v1,...,v%u" from a neuron status
   text; returns 0 when unknown. */
static unsigned
neuron_input_size (const char *text)
{
    const char *p = strstr (text, "input v1,...,v");
    if (p == NULL)
        return 0;
    p += strlen ("input v1,...,v");
    return (unsigned) strtoul (p, NULL, 10);
}

/* collect_neurons — probe /llm1../llm16 into LLMS; *in_size gets the input
   layer size parsed from the last status text.  0 on success, -1 when no
   neuron answers or the input size is unknown/unsupported. */
static int
collect_neurons (char llms[][32], int *nllm, unsigned *in_size)
{
    *nllm = 0;
    *in_size = 0;
    for (int i = 1; i <= 16 && *nllm < 16; i++)
      {
        char probe[8192];

        snprintf (llms[*nllm], sizeof llms[0], "/llm%d", i);
        if (read_root (llms[*nllm], probe, sizeof probe) > 0
            && strstr (probe, "Neuron") != NULL)
          {
            /* Parse the input size from THIS neuron's status text:
             * a failed read on a higher /llm<N> must not clobber it. */
            if (*in_size == 0)
                *in_size = neuron_input_size (probe);
            (*nllm)++;
          }
      }
    if (*nllm == 0)
      {
        /* Host mode: probe the neuron of the Linux kernel module
         * (/dev/gnuai-neuron, kernel port of neuron-translator). */
        const char *kn = "/dev/gnuai-neuron";
        if (write_root_line (kn, "status", 6) == 0)
          {
            char probe[8192];
            if (read_root (kn, probe, sizeof probe) > 0
                && strstr (probe, "\"layers\"") != NULL)
              {
                snprintf (llms[0], sizeof llms[0], "%s", kn);
                *nllm = 1;
                double d = 0;
                if (inf_json_num_field (probe, "input", &d) == 0 && d > 0)
                    *in_size = (unsigned) d;
                else if (*in_size == 0)
                    *in_size = 10;
              }
          }
      }
    if (*nllm == 0)
        return -1;
    if (*in_size == 0 || *in_size > TRAIN_VEC_MAX)
        return -1;
    return 0;
}

static void hf_train (const char *hfurl, const char *localdir);
static char *hf_fetch_list (const char *hfurl, long *out_status);
static ssize_t load_training_cache (char *buf, size_t bufsz);
static bool path_safe (const char *path);
static bool cache_has_url (const char *cache, const char *url);

/* train_text — split TEXT into chunks, feed each chunk through a neuron
   (llms[c % nllm]), and store {"input":..,"output":[..],"neuron":..} in
   /db (training_data) + the local cache.  Returns the records stored. */
static size_t
train_text (const char *source_url, long http_status, const char *text,
            char llms[][32], int nllm, unsigned in_size)
{
    static const char *chunks[TRAIN_MAX_CHUNKS];
    static size_t clens[TRAIN_MAX_CHUNKS];
    size_t nchunks = 0;
    {
        const char *p = text;
        while (*p != '\0' && nchunks < TRAIN_MAX_CHUNKS)
          {
            while (*p == '\n' || *p == ' ' || *p == '\t' || *p == '\r')
                p++;
            if (*p == '\0')
                break;
            const char *start = p;
            const char *end = p;
            while (*end != '\0')
              {
                if (end[0] == '\n' && (end[1] == '\n' || end[1] == '\0'))
                    break;
                if ((size_t) (end - start) >= TRAIN_CHUNK_MAX)
                  {
                    const char *sp = end;
                    while (sp > start && *sp != ' ' && *sp != '\n')
                        sp--;
                    end = sp > start ? sp : end;
                    break;
                  }
                end++;
              }
            size_t cl = (size_t) (end - start);
            while (cl > 0 && (start[cl - 1] == '\n' || start[cl - 1] == ' '
                              || start[cl - 1] == '\r'))
                cl--;
            if (cl > 0)
              {
                chunks[nchunks] = start;
                clens[nchunks] = cl;
                nchunks++;
              }
            p = end;
          }
    }
    if (nchunks == 0)
        return 0;
    printf ("  %zu extrait(s) à faire passer par %d neurone(s) "
            "(entrée %u)\n", nchunks, nllm, in_size);

    size_t nrec = 0;
    for (size_t c = 0; c < nchunks; c++)
      {
        char chunk[TRAIN_CHUNK_MAX + 1];
        memcpy (chunk, chunks[c], clens[c]);
        chunk[clens[c]] = '\0';

        const char *llm = nllm > 0 ? llms[c % nllm] : "host-local";
        double vec[TRAIN_VEC_MAX];
        inf_text_to_vector (chunk, vec, in_size);
        double vals[TRAIN_VEC_MAX];
        size_t nv = 0;
        if (nllm == 0)
          {
            /* host mode: the \"neuron output\" is the local histogram */
            inf_text_to_vector (chunk, vals, 5);
            nv = 5;
          }
        else
        {
        char incmd[2048];
        size_t off = 0;
        off += (size_t) snprintf (incmd + off, sizeof incmd - off, "input ");
        for (unsigned i = 0; i < in_size; i++)
            off += (size_t) snprintf (incmd + off, sizeof incmd - off,
                                      "%s%.6f", i > 0 ? "," : "", vec[i]);
        narrate_path ("write", llm);
        if (write_root (llm, incmd, strlen (incmd)) != 0)
          {
            printf ("  extrait %zu: écriture sur %s refusée (%s) — "
                    "chmod 666 %s ou root\n", c + 1, llm, strerror (errno),
                    llm);
            continue;
          }
        char out_text[8192];
        narrate_path ("read", llm);
        if (read_root (llm, out_text, sizeof out_text) < 0)
          {
            printf ("  extrait %zu: sortie de %s illisible\n", c + 1, llm);
            continue;
          }
        inf_parse_neuron_output (out_text, vals, TRAIN_VEC_MAX, &nv);
        if (nv == 0)
          {
            printf ("  extrait %zu: aucune sortie de %s\n", c + 1, llm);
            continue;
          }
        }

        /* content = {"input":..,"output":[..],"neuron":"/llmK"} */
        char ein[TRAIN_CHUNK_MAX * 6 + 8];
        inf_json_escape (chunk, ein, sizeof ein);
        char outj[2048];
        size_t oj = 0;
        oj += (size_t) snprintf (outj + oj, sizeof outj - oj, "[");
        for (size_t i = 0; i < nv; i++)
          {
            /* snprintf returns what WOULD have been written: with huge
               neuron outputs (%.6f of 1e300 is ~310 chars) oj can exceed
               sizeof outj and "sizeof outj - oj" would underflow to a
               huge size_t -> out-of-bounds write.  Clamp the accumulator
               and stop before there is no room left for "]" + NUL. */
            if (oj >= sizeof outj - 64)
                break;
            int w = snprintf (outj + oj, sizeof outj - oj, "%s%.6f",
                              i > 0 ? "," : "", vals[i]);
            if (w < 0)
                break;
            oj += (size_t) w;
            if (oj >= sizeof outj - 2)
                oj = sizeof outj - 2;
          }
        snprintf (outj + oj, sizeof outj - oj, "]");
        char content[6 * TRAIN_CHUNK_MAX + 2200];
        snprintf (content, sizeof content,
                  "{\"input\":\"%s\",\"output\":%s,\"neuron\":\"%s\"}",
                  ein, outj, llm);
        char sum[65];
        inf_sha256_hex (sum, (const unsigned char *) content,
                        strlen (content));
        char rec[300000];
        inf_training_record (rec, sizeof rec, source_url, http_status,
                             content, sum);
        printf ("  extrait %zu/%zu -> %s, sortie [%zu valeurs]\n",
                c + 1, nchunks, llm, nv);
        db_store_and_report (rec);
        training_cache_append (rec);
        nrec++;
      }
    return nrec;
}


/* --- B1: ephemeral neuron -------------------------------------------
 * /entrainement needs a mounted neuron (/llm1..N).  When none answers,
 * mount one temporarily on /llm1 (default topology 2,4,1) and drop it
 * when the ingestion is done, so the command works standalone. */
static bool g_ephemeral_llm1 = false;

/* find_neuron — locate the sigmoid-neuron-translator binary:
 * $NEURON_BIN, then the usual build/install locations, then PATH. */
static const char *
find_neuron (void)
{
    const char *env = getenv ("NEURON_BIN");
    /* Env overrides only for non-root: a root translator must not
       exec an attacker-controlled binary path from its environment. */
    if (env != NULL && env[0] != '\0' && geteuid () != 0
        && access (env, X_OK) == 0)
        return env;
    if (access ("/root/src/neuron-translator/src/sigmoid-neuron-translator",
                X_OK) == 0)
        return "/root/src/neuron-translator/src/sigmoid-neuron-translator";
    if (access ("/root/neuron-translator/src/sigmoid-neuron-translator",
                X_OK) == 0)
        return "/root/neuron-translator/src/sigmoid-neuron-translator";
    if (access ("/root/GNU-AI/neuron-translator/src/sigmoid-neuron-translator",
                X_OK) == 0)
        return "/root/GNU-AI/neuron-translator/src/sigmoid-neuron-translator";
    if (access ("/usr/local/bin/sigmoid-neuron-translator", X_OK) == 0)
        return "/usr/local/bin/sigmoid-neuron-translator";
    return "sigmoid-neuron-translator";
}

/* ensure_ephemeral_neuron — mount a neuron on /llm1 when nothing is
 * mounted there yet.  Returns 1 when /llm1 answers afterwards. */
static int
ensure_ephemeral_neuron (void)
{
    char probe[8192];
    char b[2048];
    char cmd[4600];

    if (read_root ("/llm1", probe, sizeof probe) > 0
        && strstr (probe, "Neuron") != NULL)
        return 1;                       /* already mounted */
    shell_quote (b, sizeof b, find_neuron ());
    snprintf (cmd, sizeof cmd,
              "settrans -g /llm1 2>/dev/null; rm -f /llm1; touch /llm1; "
              "settrans -a /llm1 %s 2>/dev/null", b);
    if (system (cmd) != 0)
        return 0;
    /* Load the trained model if one exists (topology 10,20,5 from
     * train-from-db.py), otherwise fall back to the default 2,4,1. */
    const char *models[] = {
        "/root/GNU-AI/model-hf-fr.nn",
        "/root/GNU-AI/model-hf.nn",
        "/root/gnuai-model.nn",
        NULL
    };
    int loaded = 0;
    for (int i = 0; models[i] != NULL && !loaded; i++)
      {
        if (access (models[i], R_OK) == 0)
          {
            char lcmd[2200];
            snprintf (lcmd, sizeof lcmd, "load %s", models[i]);
            if (write_root_line ("/llm1", lcmd, strlen (lcmd)) == 0)
              {
                sleep (1);
                if (read_root ("/llm1", probe, sizeof probe) > 0
                    && strstr (probe, "Trained") != NULL)
                  loaded = 1;
              }
          }
      }
    if (!loaded)
      {
        if (write_root_line ("/llm1", "2,4,1", 5) != 0)
            return 0;
      }
    sleep (1);
    if (read_root ("/llm1", probe, sizeof probe) <= 0
        || strstr (probe, "Neuron") == NULL)
        return 0;
    g_ephemeral_llm1 = true;
    printf ("  neurone éphémère monté sur /llm1 (%s)\n", b);
    return 1;
}

/* release_ephemeral_neuron — drop the /llm1 mount we created. */
static void
release_ephemeral_neuron (void)
{
    if (g_ephemeral_llm1)
      {
        system ("settrans -g /llm1 2>/dev/null");
        g_ephemeral_llm1 = false;
      }
}

static void
train_neurons_or_die (char llms[][32], int *nllm, unsigned *in_size)
{
    if (collect_neurons (llms, nllm, in_size) != 0)
      {
        /* B1: no instance mounted — try an ephemeral one on /llm1. */
        if (ensure_ephemeral_neuron ()
            && collect_neurons (llms, nllm, in_size) == 0)
            return;
        if (system ("command -v settrans >/dev/null 2>&1") != 0)
          {
            /* Host mode (no settrans/Hurd): no mountable neuron,
             * vectorize locally (same histogram as the trainer). */
            printf ("  mode hôte : aucun neurone montable, vectorisation "
                    "locale des extraits (5 valeurs)\n");
            *nllm = 0;
            *in_size = 5;
            return;
          }
        printf ("  aucun neurone monté (/llm1..N) ou entrée illisible : "
                "/entrainement fait passer chaque extrait par le "
                "neuron-translator\n"
                "  settrans -a /llm1 neuron-translator ...\n");
        *nllm = 0;
      }
}

/* --- /entrainement --from FILE [--resume] [--cron EXPR] (phase B3) ---
 *
 * FILE holds one source per line (hf:// or https://, '#' comments).
 * Every line is journaled in ingest_jobs (status + records_added), so
 * the state of an ingestion survives the session; --resume skips the
 * URLs already in the local training cache, and --cron installs a
 * crontab entry whose runs append to /root/.entrainement.log. */

/* db_store_rec — write one record line to /db, return 1 ok, 0
 * duplicate, -1 transport/invalid. */
static int
db_store_rec (const char *rec)
{
    char resp[2048];
    char baseline[2048];
    ssize_t blen;

    /* The slot may still hold the previous answer right after the
     * write: poll until it changes (like orch_command). */
    blen = read_root (g_db, baseline, sizeof baseline);
    if (blen >= 0)
        baseline[blen < (ssize_t) sizeof baseline - 1 ? blen
                 : (ssize_t) sizeof baseline - 1] = '\0';
    if (write_root_line (g_db, rec, strlen (rec)) != 0)
        return -1;
    for (int i = 0; i < 50; i++)
      {
        if (read_root (g_db, resp, sizeof resp) < 0)
            return -1;
        resp[strcspn (resp, "\r\n")] = '\0';
        if (blen < 0 || strcmp (resp, baseline) != 0)
            break;
        usleep (100 * 1000);
      }
    resp[strcspn (resp, "\r\n")] = '\0';
    if (strstr (resp, "\"duplicate\"") != NULL)
        return 0;
    if (strstr (resp, "\"invalid\"") != NULL
        || strstr (resp, "\"error\"") != NULL)
        return -1;
    return 1;
}

/* db_log_ingest — one ingest_jobs journal row (phase B3). */
static void
db_log_ingest (const char *source_url, const char *status, long records)
{
    char esc[2048];
    char rec[2600];
    size_t n = 0;

    for (const char *p = source_url; *p != '\0' && n + 7 < sizeof esc; p++)
      {
        if (*p == '"' || *p == '\\')
          {
            esc[n++] = '\\';
            esc[n++] = *p;
          }
        else if ((unsigned char) *p < 0x20)
          n += (size_t) snprintf (esc + n, sizeof esc - n, "\\u%04x",
                                  (unsigned) *p);
        else
          esc[n++] = *p;
      }
    esc[n] = '\0';
    snprintf (rec, sizeof rec,
              "{\"table\": \"ingest_jobs\", \"row\": {\"source_url\": "
              "\"%s\", \"status\": \"%s\", \"records_added\": %ld}}",
              esc, status, records);
    (void) db_store_rec (rec);
}

/* training_cron — install a crontab entry running the wrapper script. */
static void
training_cron (const char *path, const char *expr)
{
    const char *script = "/root/.entrainement-cron.sh";
    const char *log = "/root/.entrainement.log";
    FILE *f = fopen (script, "w");

    if (f == NULL)
      {
        printf ("  impossible d'écrire %s: %s\n", script, strerror (errno));
        return;
      }
    /* SECURITY: PATH is user-supplied and lands inside a single-quoted
       word of the generated script: escape every apostrophe
       (' -> '\'' ) so a crafted --from FILE cannot break out of the
       quoting when cron runs the script. */
    char epath[2200];
    size_t eo = 0;
    for (const char *p = path; *p != '\0' && eo + 5 < sizeof epath; p++)
      {
        if (*p == '\'')
          {
            memcpy (epath + eo, "'\\''", 4);
            eo += 4;
          }
        else
            epath[eo++] = *p;
      }
    epath[eo] = '\0';
    fprintf (f,
             "#!/bin/sh\n"
             "# GNU AI — /entrainement cron (généré, ne pas éditer)\n"
             "BIN=${INFERENCE_BIN:-/root/src/inference-translator/src/inference}\n"
             "{\n"
             "  echo \"== $(date -u '+%%Y-%%m-%%dT%%H:%%M:%%SZ') ==\"\n"
             "  printf '/entrainement --from %s --resume\\n' \"$BIN\" \\\n"
             "    --batch - --db /db 2>&1\n"
             "} >> %s 2>&1\n",
             epath, log);
    fclose (f);
    chmod (script, 0755);

    char cmd[4096];
    char qexpr[300], qscript[200];

    /* SECURITY: EXPR comes from the --cron argument and is interpolated
       into a system() command: single-quote it with shell_quote() so a
       ' in the cron expression cannot break out of the shell quoting. */
    shell_quote (qexpr, sizeof qexpr, expr);
    shell_quote (qscript, sizeof qscript, script);
    snprintf (cmd, sizeof cmd,
              "(crontab -l 2>/dev/null | grep -vF %s; "
              "echo '%s %s') | crontab - 2>/dev/null",
              qscript, qexpr, qscript);
    if (system (cmd) != 0)
      {
        printf ("  crontab indisponible — script manuel: %s\n", script);
        printf ("  planification à faire à la main: %s %s\n", expr, script);
        return;
      }
    printf ("  entrée cron installée : %s %s (log: %s)\n", expr, script,
            log);
}

/* training_from_file — the multi-source batch of phase B3. */
static void
training_from_file (const char *path, bool resume)
{
    FILE *f = fopen (path, "r");

    if (f == NULL)
      {
        printf ("  impossible d'ouvrir %s: %s\n", path, strerror (errno));
        return;
      }

    static char cache[4 * 1024 * 1024];

    if (resume)
      {
        if (load_training_cache (cache, sizeof cache) <= 0)
            cache[0] = '\0';
      }
    else
      cache[0] = '\0';

    long traites = 0, sautes = 0, doublons = 0, erreurs = 0;
    char line[2048];

    printf ("  --from %s%s (%s)\n", path, resume ? " --resume" : "",
            resume ? "cache local consulté" : "cache ignoré");
    while (fgets (line, sizeof line, f) != NULL)
      {
        char *e = line + strlen (line);
        char *s = line;

        while (e > line && (e[-1] == '\n' || e[-1] == '\r'
                            || e[-1] == ' ' || e[-1] == '\t'))
          *--e = '\0';
        while (*s == ' ' || *s == '\t')
          s++;
        if (*s == '\0' || *s == '#')
          continue;
        inf_url_trim (s);
        if (!inf_url_valid (s) && !inf_hf_url (s))
          {
            printf ("  URL refusée: %s\n", s);
            erreurs++;
            db_log_ingest (s, "error", 0);
            continue;
          }
        if (resume && cache_has_url (cache, s))
          {
            sautes++;
            printf ("  [--] %s déjà en cache, sauté\n", s);
            db_log_ingest (s, "skipped", 0);
            continue;
          }
        if (inf_hf_url (s))
          {
            hf_train (s, "./data");
            traites++;
            db_log_ingest (s, "ok", 1);
            continue;
          }
        long status;
        char *body;
        size_t blen;

        if (fetch_url (s, &status, &body, &blen) != 0)
          {
            erreurs++;
            db_log_ingest (s, "error", 0);
            continue;
          }
        if (status < 200 || status >= 300)
          {
            print_http_status (status);
            free (body);
            erreurs++;
            db_log_ingest (s, "error", 0);
            continue;
          }
        char text[262144];

        inf_html_to_text (text, sizeof text, body);
        free (body);
        char sum[65];

        inf_sha256_hex (sum, (const unsigned char *) text, strlen (text));
        char rec[300000];

        inf_training_record (rec, sizeof rec, s, status, text, sum);
        int st = db_store_rec (rec);

        if (st < 0)
          {
            erreurs++;
            db_log_ingest (s, "error", 0);
            continue;
          }
        training_cache_append (rec);
        if (st == 0)
          {
            doublons++;
            db_log_ingest (s, "duplicate", 0);
          }
        else
          {
            traites++;
            db_log_ingest (s, "ok", 1);
          }
      }
    fclose (f);
    printf ("  bilan --from %s : traités=%ld sautés=%ld doublons=%ld "
            "erreurs=%ld\n", path, traites, sautes, doublons, erreurs);
}


/* db_version_model_file — archive a .nn file into /db (table models)
 * under NAME, with version = max(existing)+1.  The binary payload is
 * hex-encoded so it survives the JSON/Text round-trip unchanged.
 * Returns the version written, or 0 on failure. */
static long
db_version_model_file (const char *path, const char *name)
{
    static char payload[200 * 1024];
    ssize_t plen = read_whole_file (path, payload, sizeof payload);
    if (plen <= 0)
        return 0;
    static char hex[400 * 1024];
    for (ssize_t i = 0; i < plen; i++)
        snprintf (hex + 2 * i, 3, "%02x", (unsigned char) payload[i]);
    hex[2 * plen] = '\0';

    static char mresp[300000];
    char mreq[512];
    long version = 1;

    snprintf (mreq, sizeof mreq,
              "{\"select\": \"models\", \"where\": {\"name\": "
              "\"%s\"}, \"limit\": 4096}", name);
    if (write_root_line (g_db, mreq, strlen (mreq)) == 0
        && read_root (g_db, mresp, sizeof mresp) >= 0)
      {
        const char *mrows = strstr (mresp, "\"rows\":");
        if (mrows != NULL)
          {
            mrows = strchr (mrows + 6, '[');
            if (mrows != NULL)
              {
                const char *q = mrows + 1;
                char mobj[4096];
                while ((q = next_json_object (q, mobj, sizeof mobj))
                       != NULL)
                  {
                    double v = 0;
                    if (inf_json_num_field (mobj, "version", &v) == 0
                        && (long) v >= version)
                        version = (long) v + 1;
                  }
              }
          }
      }
    char esc[400 * 1024 + 64];
    json_escape_into (esc, sizeof esc, hex);
    char mrec[440 * 1024];
    snprintf (mrec, sizeof mrec,
              "{\"table\": \"models\", \"row\": {\"name\": \"%s\", "
              "\"version\": %ld, \"payload\": \"%s\"}}",
              name, version, hex);
    if (db_store_rec (mrec) < 0)
        return 0;
    return version;
}

/* training_train — phase E2: /entrainement --train [--epochs N]
 *   [--topology A,B,C] [--out PATH] [--cache FILE]
 * Runs the external trainer (scripts/train-from-db.py) on the /db
 * training pairs, loads the resulting .nn on the first mounted
 * neuron, and versions it in /db (table models, name
 * "inference-trained"). */
static void
training_train (const char *arg)
{
    long epochs = 100;
    char topo[64] = "10,20,5";
    char out[512] = "/root/.gnuai-trained.nn";
    char cache[1024] = "";
    const char *p = arg + 7;

    while (*p == ' ' || *p == '\t')
        p++;
    while (*p != '\0')
      {
        if (strncmp (p, "--epochs", 8) == 0)
          {
            p += 8;
            while (*p == ' ' || *p == '\t') p++;
            epochs = strtol (p, NULL, 10);
            while (*p != ' ' && *p != '\t' && *p != '\0') p++;
          }
        else if (strncmp (p, "--topology", 10) == 0)
          {
            p += 10;
            while (*p == ' ' || *p == '\t') p++;
            size_t n = 0;
            while (*p != ' ' && *p != '\t' && *p != '\0'
                   && n + 1 < sizeof topo)
              topo[n++] = *p++;
            topo[n] = '\0';
          }
        else if (strncmp (p, "--out", 5) == 0)
          {
            p += 5;
            while (*p == ' ' || *p == '\t') p++;
            size_t n = 0;
            while (*p != ' ' && *p != '\t' && *p != '\0'
                   && n + 1 < sizeof out)
              out[n++] = *p++;
            out[n] = '\0';
          }
        else if (strncmp (p, "--cache", 7) == 0)
          {
            p += 7;
            while (*p == ' ' || *p == '\t') p++;
            size_t n = 0;
            while (*p != ' ' && *p != '\t' && *p != '\0'
                   && n + 1 < sizeof cache)
              cache[n++] = *p++;
            cache[n] = '\0';
          }
        else
          p++;
      }
    if (epochs < 1 || epochs > 100000)
        epochs = 100;

    /* locate the trainer next to the binary: <bindir>/../scripts/ */
    char script[1600];
    ssize_t n = readlink ("/proc/self/exe", script, sizeof script - 1);
    if (n > 0)
      {
        script[n] = '\0';
        char *slash = strrchr (script, '/');
        if (slash != NULL)
          {
            *slash = '\0';
            char cand[sizeof script + 64];
            snprintf (cand, sizeof cand, "%s/../scripts/train-from-db.py",
                      script);
            if (access (cand, R_OK) == 0)
              {
                size_t cl = strlen (cand);
                if (cl < sizeof script)
                  {
                    memcpy (script, cand, cl + 1);
                  }
              }
            else
              snprintf (script, sizeof script,
                        "scripts/train-from-db.py");
          }
      }
    else
      snprintf (script, sizeof script, "scripts/train-from-db.py");

    const char *db = getenv ("INFERENCE_PSQL_DB") != NULL
                     && *getenv ("INFERENCE_PSQL_DB") != '\0'
                       ? getenv ("INFERENCE_PSQL_DB") : "gnuai";
    /* log only — the run itself is a fork/execvp, never a shell */
    printf ("  lancement du trainer : python3 %s --db %s --out %s "
            "--topology %s --epochs %ld%s\n",
            script, db, out, topo, epochs,
            cache[0] != '\0' ? " --cache …" : "");
    if (run_python (script, db, out, topo, epochs, cache) != 0)
      {
        printf ("  ⚠ le trainer a échoué (données /db insuffisantes ?)\n");
        return;
      }

    /* load the trained model on the first mounted neuron */
    char llms[16][32];
    int nllm = 0;
    unsigned in_size = 0;
    if (collect_neurons (llms, &nllm, &in_size) == 0 && nllm >= 1)
      {
        char loadcmd[600];
        snprintf (loadcmd, sizeof loadcmd, "load %s\n", out);
        if (write_root (llms[0], loadcmd, strlen (loadcmd)) == 0)
          {
            char st[8192];
            if (read_root (llms[0], st, sizeof st) >= 0)
                printf ("  modèle chargé sur %s\n", llms[0]);
          }
      }

    long v = db_version_model_file (out, "inference-trained");
    if (v > 0)
        printf ("  modèle versionné dans /db (models inference-trained v%ld)\n",
                v);
    else
        printf ("  ⚠ modèle non versionné dans /db\n");
}

/* --- /entrainement --from-feedback (phase B4) ---------------------------
 *
 * Re-ingests the positively rated /reply exchanges (feedback rows
 * with rating "good") into training_data — idempotent through the
 * SHA-256 checksum — then saves the current neuron model and versions
 * it in the models table of /db. */

/* next_json_object — from P (pointing at '{' or later), copy the next
   balanced JSON object into OBJ; returns the position after it, or
   NULL when no object remains.  Quoted strings are skipped with their
   escapes so braces inside strings do not count. */
static const char *
next_json_object (const char *p, char *obj, size_t objsz)
{
    while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\r'
           || *p == '\t')
        p++;
    if (*p != '{')
        return NULL;
    size_t n = 0;
    int depth = 0;
    bool instr = false, esc = false;

    for (; *p != '\0'; p++)
      {
        char c = *p;
        if (n + 1 < objsz)
            obj[n++] = c;
        if (esc)
          esc = false;
        else if (instr && c == '\\')
          esc = true;
        else if (c == '"')
          instr = !instr;
        else if (!instr && c == '{')
          depth++;
        else if (!instr && c == '}')
          {
            depth--;
            if (depth == 0)
              {
                obj[n] = '\0';
                return p + 1;
              }
          }
      }
    return NULL;
}

/* read_whole_file — slurp PATH into a static-ish caller buffer. */
static ssize_t
read_whole_file (const char *path, char *buf, size_t bufsz)
{
    int fd = open (path, O_RDONLY);

    if (fd < 0)
        return -1;
    ssize_t n = read (fd, buf, bufsz - 1);
    close (fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return n;
}

static void
training_from_feedback (void)
{
    static char resp[300000];
    const char *req =
      "{\"select\": \"feedback\", \"where\": {\"rating\": \"good\"}, "
      "\"limit\": 4096}";

    if (write_root_line (g_db, req, strlen (req)) != 0
        || read_root (g_db, resp, sizeof resp) < 0)
      {
        printf ("  /db illisible : aucun feedback relu\n");
        return;
      }
    const char *rows = strstr (resp, "\"rows\": [");
    if (rows == NULL)
        rows = strstr (resp, "\"rows\":[");
    if (rows == NULL)
      {
        printf ("  réponse /db inattendue : %.80s\n", resp);
        return;
      }
    rows = strchr (rows + 6, '[');
    if (rows == NULL)
        return;

    long traites = 0, doublons = 0, erreurs = 0;
    const char *p = rows + 1;
    char obj[160 * 1024];

    printf ("  --from-feedback : ré-ingestion des réponses notées « good »\n");
    while ((p = next_json_object (p, obj, sizeof obj)) != NULL)
      {
        char prompt[8192] = "", response[65536] = "", src[2048] = "";
        double id = 0;

        (void) inf_json_str_field (obj, "prompt", prompt, sizeof prompt);
        (void) inf_json_str_field (obj, "response", response,
                                   sizeof response);
        (void) inf_json_str_field (obj, "source_url", src, sizeof src);
        (void) inf_json_num_field (obj, "id", &id);
        if (prompt[0] == '\0' && response[0] == '\0')
          continue;

        char content[80 * 1024];
        snprintf (content, sizeof content, "%s\n%s", prompt, response);
        char url[2048];
        snprintf (url, sizeof url, "feedback://%lld", (long long) id);
        char sum[65];
        inf_sha256_hex (sum, (const unsigned char *) content,
                        strlen (content));
        char rec[200 * 1024];
        inf_training_record (rec, sizeof rec, url, 0, content, sum);
        int st = db_store_rec (rec);

        if (st < 0)
          {
            erreurs++;
            continue;
          }
        training_cache_append (rec);
        if (st == 0)
          doublons++;
        else
          {
            traites++;
            printf ("  [+] feedback #%lld ré-ingéré (%s)\n",
                    (long long) id, src[0] != '\0' ? src : url);
          }
      }
    db_log_ingest ("feedback://good",
                   erreurs > 0 ? "error" : "ok", traites + doublons);
    printf ("  bilan --from-feedback : traités=%ld doublons=%ld "
            "erreurs=%ld\n", traites, doublons, erreurs);

    /* Version the current neuron model in /db (table models). */
    char llms[16][32];
    int nllm = 0;
    unsigned in_size = 0;

    if (collect_neurons (llms, &nllm, &in_size) != 0 || nllm < 1)
      {
        printf ("  aucun neurone monté : modèle non versionné\n");
        return;
      }
    const char *llm = llms[0];
    const char *mpath = "/root/.gnuai-model.nn";
    char savecmd[256];

    snprintf (savecmd, sizeof savecmd, "save %s\n", mpath);
    if (write_root (llm, savecmd, strlen (savecmd)) != 0)
      {
        printf ("  %s ne répond pas : modèle non versionné\n", llm);
        return;
      }
    static char payload[200 * 1024];
    ssize_t plen = read_whole_file (mpath, payload, sizeof payload);
    if (plen <= 0)
      {
        printf ("  %s n'a pas écrit %s : modèle non versionné\n",
                llm, mpath);
        return;
      }
    /* the .nn format is binary: store it hex-encoded so the TEXT
       payload survives the JSON round-trip unchanged */
    static char hex[400 * 1024];
    for (ssize_t i = 0; i < plen; i++)
        snprintf (hex + 2 * i, 3, "%02x",
                  (unsigned char) payload[i]);
    hex[2 * plen] = '\0';
    /* current version of the model name */
    static char mresp[300000];
    const char *mreq =
      "{\"select\": \"models\", \"where\": {\"name\": "
      "\"sigmoid-default\"}, \"limit\": 4096}";
    long version = 1;

    if (write_root_line (g_db, mreq, strlen (mreq)) == 0
        && read_root (g_db, mresp, sizeof mresp) >= 0)
      {
        const char *mrows = strstr (mresp, "\"rows\":");
        if (mrows != NULL)
          {
            mrows = strchr (mrows + 6, '[');
            if (mrows != NULL)
              {
                const char *q = mrows + 1;
                char mobj[4096];
                while ((q = next_json_object (q, mobj, sizeof mobj))
                       != NULL)
                  {
                    double v = 0;
                    if (inf_json_num_field (mobj, "version", &v) == 0
                        && (long) v >= version)
                        version = (long) v + 1;
                  }
              }
          }
      }
    char mrec[440 * 1024];

    snprintf (mrec, sizeof mrec,
              "{\"table\": \"models\", \"row\": {\"name\": "
              "\"sigmoid-default\", \"version\": %ld, \"payload\": \"%s\"}}",
              version, hex);
    if (db_store_rec (mrec) >= 0)
        printf ("  modèle %s versionné dans /db (models v%ld,neurone %s)\n",
                "sigmoid-default", version, llm);
    else
        printf ("  ⚠ le modèle n'a pas pu être versionné dans /db\n");
}

void cmd_training_impl (const char *arg);
void
cmd_training (const char *arg)
{
    cmd_training_impl (arg);
    release_ephemeral_neuron ();
}
void
cmd_training_impl (const char *arg)
{
    char urlbuf[2048], dirbuf[1024] = "";
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage: /entrainement URL|hf://... [dossier-local]\n"
                "    URL      : page de dataset (ex. https://huggingface.co/datasets)\n"
                "    hf://…   : bucket/dataset/model HF (ex. hf://buckets/<owner>/<bucket>),\n"
                "               téléchargé dans [dossier-local] (défaut ./data)\n");
        return;
      }
    /* Phase E2: /entrainement --train [--epochs N] [--topology A,B,C]
     *   [--out PATH] [--cache FILE] */
    if (strncmp (arg, "--train", 7) == 0)
      {
        training_train (arg);
        return;
      }
    /* Phase B3: --from FILE [--resume] [--cron "EXPR"] */
    if (strncmp (arg, "--from", 6) == 0)
      {
        char fromfile[1024] = "";
        bool resume = false;
        const char *cron = NULL;
        const char *p = arg + 6;

        while (*p == ' ' || *p == '\t')
          p++;
        /* Phase B4: /entrainement --from-feedback (or --from feedback) */
        if (strncmp (p, "-feedback", 9) == 0
            || strncmp (p, "feedback", 8) == 0)
          {
            training_from_feedback ();
            return;
          }
        {
          size_t n = 0;

          while (*p != '\0' && *p != ' ' && *p != '\t'
                 && n + 1 < sizeof fromfile)
            fromfile[n++] = *p++;
          fromfile[n] = '\0';
        }
        while (*p != '\0')
          {
            while (*p == ' ' || *p == '\t')
              p++;
            if (strncmp (p, "--resume", 8) == 0)
              {
                resume = true;
                p += 8;
              }
            else if (strncmp (p, "--cron", 6) == 0)
              {
                p += 6;
                while (*p == ' ' || *p == '\t')
                  p++;
                if (*p == '"')
                  {
                    char expr[128];
                    size_t n = 0;

                    p++;
                    while (*p != '\0' && *p != '"' && n + 1 < sizeof expr)
                      expr[n++] = *p++;
                    expr[n] = '\0';
                    if (*p == '"')
                      p++;
                    cron = strdup (expr);
                  }
              }
            else if (*p != '\0')
              p++;
          }
        if (fromfile[0] == '\0')
          {
            printf ("  usage: /entrainement --from FILE|--from-feedback [--resume] "
                    "[--cron \"*/30 * * * *\"]\n");
            return;
          }
        if (cron != NULL)
          training_cron (fromfile, cron);
        else
          training_from_file (fromfile, resume);
        return;
      }
    int nf = sscanf (arg, "%2047s %1023s", urlbuf, dirbuf);
    if (nf < 1)
      {
        printf ("  usage: /entrainement URL|hf://... [dossier-local]\n"
                "         /entrainement --from FILE [--resume] "
                "         /entrainement --train [--epochs N] [--out PATH]\n"
                "[--cron \"EXPR\"]\n");
        return;
      }
    inf_url_trim (urlbuf);
    if (inf_hf_url (urlbuf))
      {
        hf_train (urlbuf, nf >= 2 && dirbuf[0] != '\0' ? dirbuf : "./data");
        return;
      }
    if (!inf_url_valid (urlbuf))
      {
        printf ("  URL invalide: http://, https:// ou hf:// requis\n");
        return;
      }
    long status;
    char *body;
    size_t blen;
    if (fetch_url (urlbuf, &status, &body, &blen) != 0)
        return;
    print_http_status (status);
    if (status < 200 || status >= 300)
      {
        free (body);
        return;
      }
    char text[262144];
    inf_html_to_text (text, sizeof text, body);
    free (body);
    if (text[0] == '\0')
      {
        printf ("  page sans texte exploitable\n");
        return;
      }
    static char llms[16][32];
    int nllm = 0;
    unsigned in_size = 0;
    train_neurons_or_die (llms, &nllm, &in_size);
    if (nllm == 0)
        return;
    size_t n = train_text (urlbuf, status, text, llms, nllm, in_size);
    printf ("  %zu enregistrement(s) d'entraînement écrits dans /db\n", n);
}

/* --- /hf: Hugging Face hf:// over plain HTTP (httpfs + /etc/hosts auto) - */

/* path_safe — reject path traversal in bucket file paths. */
static bool
path_safe (const char *path)
{
    if (path == NULL || *path == '\0' || *path == '/')
        return false;
    const char *p = path;
    while (*p != '\0')
      {
        const char *seg = p;
        while (*p != '\0' && *p != '/')
            p++;
        size_t sl = (size_t) (p - seg);
        if (sl == 2 && seg[0] == '.' && seg[1] == '.')
            return false;
        if (*p == '/')
            p++;
      }
    return true;
}

/* hf_fetch_list — fetch the HF tree API for HFURL, following the
   Link rel="next" pagination (the API returns at most 1000 entries per
   page); returns a malloc'd JSON array body (caller frees) or NULL. */
static char *
hf_fetch_list (const char *hfurl, long *out_status)
{
    char api[2048];
    if (inf_hf_api_url (hfurl, api, sizeof api) == 0)
      {
        printf ("  URL hf:// invalide (attendu: hf://buckets|datasets|models/<owner>/<repo>[/prefix])\n");
        return NULL;
      }
    char *acc = malloc (2);
    if (acc == NULL)
        return NULL;
    acc[0] = '[';
    acc[1] = '\0';
    size_t alen = 1, acap = 2;
    char url[2200];
    snprintf (url, sizeof url, "%s", api);
    long status = 0;
    for (int page = 0; page < 64; page++)   /* hard cap: 64 pages */
      {
        char *body;
        size_t blen;
        char headers[16384];
        if (fetch_url_h (url, &status, &body, &blen, headers, sizeof headers) != 0)
          {
            free (acc);
            return NULL;
          }
        print_http_status (status);
        if (status < 200 || status >= 300)
          {
            free (body);
            free (acc);
            return NULL;
          }
        if (inf_hf_array_merge (&acc, &alen, &acap, body) == 0)
          {
            free (body);
            free (acc);
            return NULL;
          }
        free (body);
        char next[2048];
        if (inf_hf_link_next (headers, next, sizeof next) == 0)
            break;                        /* last page */
        snprintf (url, sizeof url, "%s", next);
      }
    *out_status = status;
    return acc;
}

static void
hf_list (const char *hfurl)
{
    char kind[16], owner[256], repo[256], prefix[1024];
    if (!inf_hf_parse (hfurl, kind, sizeof kind, owner, sizeof owner,
                       repo, sizeof repo, prefix, sizeof prefix))
        return;
    long status;
    char *tree = hf_fetch_list (hfurl, &status);
    if (tree == NULL)
        return;
    size_t n = inf_json_array_count (tree);
    printf ("  %zu entrée(s) dans %s :\n", n, hfurl);
    for (size_t i = 0; i < n && i < 200; i++)
      {
        char obj[4096];
        if (inf_json_array_object (tree, i, obj, sizeof obj) == 0)
            break;
        char path[1024] = "", type[32] = "";
        double size = 0;
        (void) inf_json_str_field (obj, "path", path, sizeof path);
        (void) inf_json_str_field (obj, "type", type, sizeof type);
        (void) inf_json_num_field (obj, "size", &size);
        if (!inf_hf_path_match (prefix, path))
            continue;
        printf ("    %-6s %8.0f  %s\n", type, size, path);
      }
    free (tree);
}

/* hf_ingest_text — convert one training text into DB-readable records:
   chunked, checksummed, written to /db (training_data) + local cache. */
static size_t
hf_ingest_text (const char *source_url, long http_status, const char *text)
{
    size_t nrec = 0;
    const char *p = text;
    while (*p != '\0' && nrec < 64)
      {
        while (*p == '\n' || *p == ' ' || *p == '\r')
            p++;
        if (*p == '\0')
            break;
        const char *start = p;
        const char *end = p;
        while (*end != '\0' && (size_t) (end - start) < 8000)
          {
            if (end[0] == '\n' && (end[1] == '\n' || end[1] == '\0'))
              {
                end++;
                break;
              }
            end++;
          }
        size_t cl = (size_t) (end - start);
        while (cl > 0 && (start[cl - 1] == '\n' || start[cl - 1] == ' '
                          || start[cl - 1] == '\r'))
            cl--;
        if (cl == 0)
            break;
        char chunk[8001];
        memcpy (chunk, start, cl);
        chunk[cl] = '\0';
        char sum[65];
        inf_sha256_hex (sum, (const unsigned char *) chunk, cl);
        char rec[300000];
        inf_training_record (rec, sizeof rec, source_url, http_status,
                             chunk, sum);
        db_store_and_report (rec);
        training_cache_append (rec);
        nrec++;
        p = end;
      }
    return nrec;
}

/* B2: the httpfs window caps one read at 64 KiB — a bigger file is
 * truncated; such a record is stored with http_status 206 (partial),
 * never silently as a complete 200. */
#define HF_WINDOW_MAX 65536

/* cache_has_url — resume support: true when the cache NDJSON already
 * carries a record for this source URL. */
static bool
cache_has_url (const char *cache, const char *url)
{
    char needle[2200];

    if (snprintf (needle, sizeof needle, "\"source_url\":\"%s\"", url)
        >= (int) sizeof needle)
        return false;
    return strstr (cache, needle) != NULL;
}

static void
hf_sync (const char *hfurl, const char *localdir, bool resume)
{
    char kind[16], owner[256], repo[256], prefix[1024];
    if (!inf_hf_parse (hfurl, kind, sizeof kind, owner, sizeof owner,
                       repo, sizeof repo, prefix, sizeof prefix))
      {
        printf ("  URL hf:// invalide\n");
        return;
      }
    char q[2100];
    shell_quote (q, sizeof q, localdir);
    char cmd[4400];
    snprintf (cmd, sizeof cmd, "mkdir -p %s", q);
    if (system (cmd) != 0)
      {
        printf ("  impossible de créer %s\n", localdir);
        return;
      }
    long status;
    char *tree = hf_fetch_list (hfurl, &status);
    if (tree == NULL)
        return;
    size_t n = inf_json_array_count (tree);
    size_t nfiles = 0, nrec = 0, nskip = 0;
    static char cache[4 * 1024 * 1024];
    if (resume)
      {
        ssize_t cn = load_training_cache (cache, sizeof cache);

        size_t nlines = 0;

        if (cn <= 0)
            cache[0] = '\0';
        else
            for (const char *q = cache; *q != '\0'; q++)
                if (*q == '\n')
                    nlines++;
        printf ("  --resume : %zu enregistrement(s) déjà en cache\n", nlines);
      }
    else
        cache[0] = '\0';
    printf ("  sync de %s vers %s (%zu entrée(s))\n", hfurl, localdir, n);
    for (size_t i = 0; i < n && i < 200; i++)
      {
        char obj[4096];
        if (inf_json_array_object (tree, i, obj, sizeof obj) == 0)
            break;
        char path[1024] = "", type[32] = "";
        (void) inf_json_str_field (obj, "path", path, sizeof path);
        (void) inf_json_str_field (obj, "type", type, sizeof type);
        if (!inf_hf_path_match (prefix, path))
            continue;
        if (strcmp (type, "file") != 0 || !path_safe (path))
            continue;
        char resolve[2048];
        if (inf_hf_resolve_url (hfurl, path, resolve, sizeof resolve) == 0)
            continue;
        if (resume && cache_has_url (cache, resolve))
          {
            nskip++;
            printf ("  [--] %s déjà ingéré, sauté\n", path);
            continue;
          }
        double fsize = 0;
        (void) inf_json_num_field (obj, "size", &fsize);
        char *body;
        size_t blen;
        long fstatus;
        if (fetch_url (resolve, &fstatus, &body, &blen) != 0)
            continue;
        print_http_status (fstatus);
        if (fstatus < 200 || fstatus >= 300)
          {
            free (body);
            continue;
          }
        /* write the local copy */
        char lp[4200];
        snprintf (lp, sizeof lp, "%s/%s", localdir, path);
        char *slash;
        for (slash = lp + strlen (localdir); *slash != '\0'; slash++)
            if (*slash == '/' && slash[1] != '\0')
              {
                *slash = '\0';
                mkdir (lp, 0755);
                *slash = '/';
              }
        int fd = open (lp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0)
          {
            size_t off = 0;
            while (off < blen)
              {
                ssize_t wn = write (fd, body + off, blen - off);
                if (wn <= 0)
                    break;
                off += (size_t) wn;
              }
            close (fd);
          }
        /* convert the training data into DB-readable records; a file
         * larger than the httpfs window arrives truncated: mark it
         * 206 so the base never stores a partial body as complete. */
        long rec_status = fstatus;
        bool truncated = fsize > HF_WINDOW_MAX || blen >= HF_WINDOW_MAX;

        if (truncated)
            rec_status = 206;
        char text[262144];
        inf_html_to_text (text, sizeof text, body);
        nrec += hf_ingest_text (resolve, rec_status, text);
        free (body);
        nfiles++;
        printf ("  [%zu/%zu] %s -> %s (%zu octets%s)\n", nfiles, n, path,
                lp, blen, truncated ? ", tronqué (206)" : "");
      }
    free (tree);
    printf ("  sync terminé: %zu fichier(s), %zu enregistrement(s) dans /db"
            "%s%zu sauté(s)\n",
            nfiles, nrec, resume ? ", " : "", nskip);
}

void
cmd_hf (const char *arg)
{
    if (arg == NULL || *arg == '\0')
      {
        printf ("  usage:\n"
                "    /hf list hf://buckets/<owner>/<bucket>[/prefix]\n"
                "    /hf sync hf://buckets/<owner>/<bucket>[/prefix] <dossier-local>\n"
                "  (aussi hf://datasets/... et hf://models/... ; sync convertit\n"
                "   les fichiers en enregistrements /db training_data)\n");
        return;
      }
    /* tokenize: "--resume" may appear anywhere; url is the hf:// token,
     * dir the remaining non-flag token. */
    char sub[16] = "", url[2048] = "", dir[1024] = "";
    bool resume = false;
    {
        char tmp[4200];
        snprintf (tmp, sizeof tmp, "%s", arg);
        char *save = NULL;
        for (char *tok = strtok_r (tmp, " \t", &save);
             tok != NULL; tok = strtok_r (NULL, " \t", &save))
          {
            if (strcmp (tok, "--resume") == 0)
                resume = true;
            else if (sub[0] == '\0')
                snprintf (sub, sizeof sub, "%s", tok);
            else if (strncmp (tok, "hf://", 5) == 0 && url[0] == '\0')
                snprintf (url, sizeof url, "%s", tok);
            else if (dir[0] == '\0')
                snprintf (dir, sizeof dir, "%s", tok);
          }
    }
    if (sub[0] == '\0' || url[0] == '\0')
      {
        printf ("  usage: /hf list <hf://...>  ou  /hf sync [--resume] <hf://...> <dossier>\n");
        return;
      }
    if (strcmp (sub, "list") == 0)
        hf_list (url);
    else if (strcmp (sub, "sync") == 0)
      {
        if (dir[0] == '\0')
          {
            printf ("  usage: /hf sync [--resume] <hf://...> <dossier-local>\n");
            return;
          }
        hf_sync (url, dir, resume);
      }
    else
        printf ("  sous-commande inconnue: %s (list | sync)\n", sub);
}

/* --- /db: explore and search the database ------------------------------ */

/* db_status — write {"status": true} to /db, read and show the answer. */
static void
db_status (void)
{
    const char *req = "{\"status\": true}";
    if (inf_client_color ())
        printf ("\033[2m→ write %s\033[0m\n", g_db);
    else
        printf ("→ write %s\n", g_db);
    if (write_root_line (g_db, req, strlen (req)) != 0)
      {
        printf ("  /db injoignable (%s) — montez db-translator :\n"
                "    settrans -a /db db-translator --conninfo \"dbname=gnuai\"\n",
                strerror (errno));
        return;
      }
    char resp[8192];
    if (inf_client_color ())
        printf ("\033[2m→ read %s\033[0m\n", g_db);
    else
        printf ("→ read %s\n", g_db);
    if (read_root (g_db, resp, sizeof resp) < 0)
      {
        printf ("  pas de réponse de %s\n", g_db);
        return;
      }
    resp[strcspn (resp, "\r\n")] = '\0';
    char hl[32768];
    inf_json_highlight (hl, sizeof hl, resp, inf_client_color ());
    printf ("  db: %s\n", hl);
}

/* load the training cache (the local mirror of /db training_data). */
static ssize_t
load_training_cache (char *buf, size_t bufsz)
{
    if (g_training_cache == NULL || g_training_cache[0] == '\0')
        return -1;
    int fd = open (g_training_cache, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read (fd, buf, bufsz - 1);
    close (fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return n;
}

/* db_load_records — load training_data records from /db into BUF as
   NDJSON lines (one JSON object per line, each with a "content" field):
   1. the /db/training_data node (data-base netfs, phase 2+);
   2. the {"select": …} line protocol on /db (phase 2);
   3. psql(1) when available (a phase 1 /db serves no reads).
   Returns the length written, or -1 when /db is unreachable or serves
   nothing usable (the caller then falls back to the local cache). */
static ssize_t
db_load_records (char *buf, size_t bufsz)
{
    char path[256];
    snprintf (path, sizeof path, "%s/training_data", g_db);
    ssize_t n = read_root (path, buf, bufsz - 1);
    if (n >= 0)
      {
        buf[n] = '\0';
        if (strchr (buf, '{') != NULL)
            return n;
      }
    const char *req = "{\"select\":{\"table\":\"training_data\",\"limit\":100000}}";
    if (write_root_line (g_db, req, strlen (req)) == 0)
      {
        n = read_root (g_db, buf, bufsz - 1);
        if (n > 0)
          {
            buf[n] = '\0';
            if (strstr (buf, "content") != NULL)
                return n;
          }
      }
    const char *dbn = getenv ("INFERENCE_PSQL_DB");
    if (dbn == NULL || *dbn == '\0')
        dbn = "gnuai";
    /* INFERENCE_PSQL_DB is environment-controlled: single-quote it as
     * one shell word so it can never break out of the psql argument
     * (command injection). */
    char qdb[256];
    shell_quote (qdb, sizeof qdb, dbn);
    char cmd[512];
    /* The SQL role of the current user does not necessarily exist (root,
     * claire...): prefer the postgres user via sudo when possible,
     * otherwise psql directly. */
    if (system ("command -v sudo >/dev/null 2>&1 && sudo -n -u postgres true "
                "2>/dev/null") == 0)
        snprintf (cmd, sizeof cmd,
                  "sudo -u postgres psql -d %s -tA -c \"select row_to_json(t) "
                  "from training_data t order by id desc limit 200000\" "
                  "2>/dev/null", qdb);
    else
        snprintf (cmd, sizeof cmd,
                  "psql -d %s -tA -c \"select row_to_json(t) from "
                  "training_data t order by id desc limit 200000\" "
                  "2>/dev/null", qdb);
    FILE *pp = popen (cmd, "r");
    if (pp == NULL)
        return -1;
    size_t w = 0;
    char line[300000];
    while (w + 1 < bufsz && fgets (line, sizeof line, pp) != NULL)
      {
        size_t l = strlen (line);
        if (l > 0 && line[l - 1] == '\n')
            l--;
        if (l == 0 || strchr (line, '{') == NULL)
            continue;
        if (w + l + 1 >= bufsz)
            break;
        memcpy (buf + w, line, l);
        w += l;
        buf[w++] = '\n';
      }
    pclose (pp);
    buf[w] = '\0';
    return w > 0 ? (ssize_t) w : -1;
}

/* db_source — the training records behind /reply and /db search|list:
   /db first (source of truth), the local NDJSON cache as fallback. */
static ssize_t
db_source (char *buf, size_t bufsz)
{
    ssize_t n = db_load_records (buf, bufsz);
    if (n > 0)
        return n;
    return load_training_cache (buf, bufsz);
}

static void
db_search (const char *query)
{
    static char cache[4 * 1024 * 1024];
    if (db_source (cache, sizeof cache) <= 0)
      {
        printf ("  cache d'entraînement vide (%s) — /learn, /entrainement "
                "ou /hf sync d'abord\n",
                g_training_cache != NULL ? g_training_cache : "?");
        return;
      }
    static char hits[512 * 1024];
    size_t n = inf_training_search_list (cache, query, hits, sizeof hits,
                                         50);
    printf ("  %zu enregistrement(s) de /db correspondent à « %s » :\n",
            n, query);
    size_t shown = 0;
    for (char *line = strtok (hits, "\n"); line != NULL && shown < 20;
         line = strtok (NULL, "\n"))
      {
        char url[2048] = "", content[262144];
        (void) inf_json_str_field (line, "source_url", url, sizeof url);
        if (inf_json_str_field (line, "content", content, sizeof content)
            != 0)
            content[0] = '\0';
        /* presentation: same decoding as /reply, then collapse newlines
           so the preview stays on one line */
        decode_training_text (content, sizeof content);
        for (char *p = content; *p != '\0'; p++)
          if (*p == '\n' || *p == '\r' || *p == '\t')
            *p = ' ';
        content[240] = '\0';
        printf ("    %s\n      %s%s\n", url[0] != '\0' ? url : "(sans url)",
                content, strlen (content) >= 240 ? "…" : "");
        shown++;
      }
}

static void
db_list (const char *nstr)
{
    static char cache[4 * 1024 * 1024];
    if (db_source (cache, sizeof cache) <= 0)
      {
        printf ("  cache vide (%s)\n",
                g_training_cache != NULL ? g_training_cache : "?");
        return;
      }
    long max = nstr != NULL && *nstr != '\0' ? strtol (nstr, NULL, 10)
                                              : 100;
    if (max <= 0 || max > 1000)
        max = 100;
    /* count lines, then show the last MAX */
    size_t total = 0;
    for (const char *p = cache; *p != '\0'; p++)
        if (*p == '\n')
            total++;
    printf ("  %zu enregistrement(s) dans le cache de /db, les %ld derniers :\n",
            total, max);
    size_t skip = total > (size_t) max ? total - (size_t) max : 0;
    size_t i = 0, shown = 0;
    for (char *line = strtok (cache, "\n"); line != NULL;
         line = strtok (NULL, "\n"))
      {
        if (i++ < skip)
            continue;
        char url[2048] = "", sum[65] = "";
        (void) inf_json_str_field (line, "source_url", url, sizeof url);
        (void) inf_json_str_field (line, "checksum", sum, sizeof sum);
        printf ("    %s  [%s]\n", url[0] != '\0' ? url : "(sans url)",
                sum[0] != '\0' ? sum : "?");
        if (++shown >= (size_t) max)
            break;
      }
}

/* --- GTD workflow: delegation to ~/launch_inference.py --------------------
   Commands documented in /help (section "GTD workflow") but outside
   the frozen inf_actions[] table: /inbox /project /cap /url /auto.
   The argument is passed to launch_inference.py with shell escaping. */
void
cmd_workflow (const char *sub, const char *arg)
{
    const char *home = getenv ("HOME");
    char script[4096];
    snprintf (script, sizeof script, "%s/launch_inference.py",
              (home != NULL && *home != '\0') ? home : ".");
    if (access (script, R_OK) != 0)
      {
        printf ("  %s introuvable — le workflow GTD n'est pas installé ici\n",
                script);
        return;
      }
    /* The argument is passed as ONE single-quoted shell word: only
       apostrophes are escaped (' -> '\\'') AND the whole argument is
       enclosed in quotes, so metacharacters (; | & $ ( ) ` > <) in the
       user text can never be interpreted by /bin/sh (injection). */
    char q[8192];
    size_t o = 0;
    for (const char *p = (arg != NULL) ? arg : ""; *p != '\0' && o < sizeof q - 5;
         p++)
      {
        if (*p == '\'')
          {
            memcpy (q + o, "'\\''", 4);
            o += 4;
          }
        else
            q[o++] = *p;
      }
    q[o] = '\0';
    /* $HOME can contain spaces or shell metacharacters: quote the script
       path as ONE shell word so it can never break out of the command. */
    char qscript[4200];
    shell_quote (qscript, sizeof qscript, script);
    char cmd[16384];
    snprintf (cmd, sizeof cmd, "python3 %s %s '%s'", qscript, sub, q);
    printf ("  $ launch_inference.py %s\n", sub);
    int rc = system (cmd);
    if (rc != 0)
        printf ("  (launch_inference.py a retourné %d)\n", rc);
}

/* json_escape — alias of json_escape_into (single shared escaper). */
static size_t
json_escape (char *dst, size_t dstsz, const char *src)
{
    return json_escape_into (dst, dstsz, src);
}

/* Tables known to the db-translator (contract.c). */
static const char *const db_known_tables[] =
  {
    "runs", "run_instances", "incidents", "training_data", "ingest_jobs",
    "aggregator_state", "feedback", "models", "curated_datasets", NULL
  };

/* /db put [table] <title> <content...> — insertion via the /db
 * translator (db-translator → PostgreSQL), line JSON protocol
 * {"table","row"}.  Without an explicit table, the note goes into
 * "feedback" (prompt=title, response=content, rating="note"). */
static void
db_put (const char *rest)
{
    char table[64] = "feedback";
    char titre[256] = "";
    const char *p = rest;
    while (*p == ' ')
        p++;
    char w1[64] = "";
    size_t i = 0;
    while (p[i] != '\0' && p[i] != ' ' && i < sizeof w1 - 1)
      {
        w1[i] = p[i];
        i++;
      }
    w1[i] = '\0';
    int known = 0;
    for (int k = 0; db_known_tables[k] != NULL; k++)
        if (strcmp (w1, db_known_tables[k]) == 0)
          {
            known = 1;
            break;
          }
    if (known)
      {
        snprintf (table, sizeof table, "%s", w1);
        p += i;
        while (*p == ' ')
            p++;
      }
    size_t j = 0;
    while (p[j] != '\0' && p[j] != ' ' && j < sizeof titre - 1)
      {
        titre[j] = p[j];
        j++;
      }
    titre[j] = '\0';
    p += j;
    while (*p == ' ')
        p++;
    if (titre[0] == '\0' || *p == '\0')
      {
        printf ("  usage: /db put [table] <titre> <contenu...>\n"
                "         tables: feedback (défaut) runs run_instances "
                "incidents training_data\n         ingest_jobs "
                "aggregator_state models curated_datasets\n");
        return;
      }
    char et[600], ec[16000], rec[17000];
    json_escape (et, sizeof et, titre);
    json_escape (ec, sizeof ec, p);
    if (strcmp (table, "feedback") == 0)
        snprintf (rec, sizeof rec,
                  "{\"table\": \"feedback\", \"row\": {\"prompt\": \"%s\", "
                  "\"response\": \"%s\", \"rating\": \"good\", "
                  "\"source_url\": \"cli://db-put\"}}", et, ec);
    else
        snprintf (rec, sizeof rec,
                  "{\"table\": \"%s\", \"row\": {\"titre\": \"%s\", "
                  "\"contenu\": \"%s\"}}", table, et, ec);
    int st = db_store_rec (rec);
    if (st == 1)
        printf ("  enregistré dans /db (table %s) : %s\n", table, titre);
    else if (st == 0)
        printf ("  doublon ignoré (table %s) : %s\n", table, titre);
    else
        printf ("  échec d'écriture dans /db — translator monté ? "
                "champs requis par la table « %s » ?\n", table);
}

/* /db get [table] — read via the /db translator (default: feedback). */
static void
db_get (const char *rest)
{
    char table[64] = "feedback";
    if (rest != NULL && *rest != '\0')
      {
        size_t i = 0;
        while (rest[i] != '\0' && rest[i] != ' ' && i < sizeof table - 1)
          {
            table[i] = rest[i];
            i++;
          }
        table[i] = '\0';
      }
    /* SECURITY: the table name is user input interpolated into the
       JSON request sent to /db: JSON-escape it so a quote in
       "/db get x\"..." cannot alter the request structure. */
    char et[256];
    char req[512];
    json_escape (et, sizeof et, table);
    snprintf (req, sizeof req, "{\"select\": \"%s\", \"limit\": 200}", et);
    static char resp[1024 * 1024];
    if (write_root_line (g_db, req, strlen (req)) != 0
        || read_root (g_db, resp, sizeof resp) < 0)
      {
        printf ("  /db illisible — translator monté ? "
                "(settrans -a /db db-translator --conninfo \"dbname=gnuai\")\n");
        return;
      }
    const char *rows = strstr (resp, "\"rows\"");
    if (rows == NULL)
      {
        printf ("  réponse /db inattendue : %.120s\n", resp);
        return;
      }
    rows = strchr (rows, '[');
    if (rows == NULL)
        return;
    long n = 0;
    char obj[65536];
    for (const char *q = rows + 1;
         n < 50 && (q = next_json_object (q, obj, sizeof obj)) != NULL;)
      {
        char t[256] = "", c[4096] = "";
        (void) inf_json_str_field (obj, "prompt", t, sizeof t);
        (void) inf_json_str_field (obj, "titre", t, sizeof t);
        (void) inf_json_str_field (obj, "response", c, sizeof c);
        (void) inf_json_str_field (obj, "contenu", c, sizeof c);
        printf ("  - %s\n    %s\n", t[0] != '\0' ? t : obj, c);
        n++;
      }
    printf ("  %ld ligne(s) dans la table « %s »\n", n, table);
}

/* /cache [status] | /cache clear — local training cache (NDJSON). */
void
cmd_cache (const char *arg)
{
    const char *p = g_training_cache;

    if (arg == NULL || *arg == '\0' || strcmp (arg, "status") == 0)
      {
        struct stat st;
        if (p == NULL || p[0] == '\0' || stat (p, &st) != 0)
          {
            printf ("  cache d'entraînement : %s (absent)\n",
                    p != NULL ? p : "?");
            return;
          }
        unsigned long n = 0;
        FILE *f = fopen (p, "r");
        if (f != NULL)
          {
            char l[65536];
            while (fgets (l, sizeof l, f) != NULL)
                n++;
            fclose (f);
          }
        printf ("  cache d'entraînement : %s\n", p);
        printf ("  taille : %lld octets, %lu enregistrement(s)\n",
                (long long) st.st_size, n);
        return;
      }
    if (strcmp (arg, "clear") == 0 || strcmp (arg, "vider") == 0)
      {
        if (p == NULL || p[0] == '\0')
          {
            printf ("  aucun cache configuré ($INFERENCE_TRAINING)\n");
            return;
          }
        int fd = open (p, O_WRONLY | O_TRUNC);
        if (fd < 0)
          {
            printf ("  vidage impossible : %s: %s\n", p, strerror (errno));
            return;
          }
        close (fd);
        printf ("  cache vidé : %s (0 octet)\n", p);
        return;
      }
    printf ("  usage: /cache [status] | /cache clear\n");
}

void
cmd_db (const char *arg)
{
    char sub[16] = "";
    const char *rest = "";
    if (arg != NULL && *arg != '\0')
      {
        int nf = sscanf (arg, "%15s", sub);
        if (nf == 1)
          {
            rest = arg + strlen (sub);
            while (*rest == ' ')
                rest++;
          }
      }
    if (sub[0] == '\0' || strcmp (sub, "status") == 0)
        db_status ();
    else if (strcmp (sub, "put") == 0)
        db_put (rest);
    else if (strcmp (sub, "get") == 0)
        db_get (rest);
    else if (strcmp (sub, "search") == 0)
      {
        if (*rest == '\0')
          {
            printf ("  usage: /db search MOT [MOT...]\n");
            return;
          }
        db_search (rest);
      }
    else if (strcmp (sub, "list") == 0)
        db_list (rest);
    else if (strcmp (sub, "sync") == 0)
      {
        /* pull the training_data records from /db into the local cache,
           skipping checksums already present (anti-duplicate) */
        static char recs[4 * 1024 * 1024];
        ssize_t n = db_load_records (recs, sizeof recs);
        if (n <= 0)
          {
            printf ("  /db ne sert aucune lecture ici (phase 1) et psql est indisponible\n"
                    "  compteur direct : psql -d gnuai -tAc 'select count(*) from training_data'\n");
            return;
          }
        static char existing[4 * 1024 * 1024];
        ssize_t en = load_training_cache (existing, sizeof existing);
        if (en < 0)
          {
            en = 0;
            existing[0] = '\0';
          }
        static char fresh[4 * 1024 * 1024];
        size_t fl = inf_training_filter_new (fresh, sizeof fresh, recs,
                                             existing);
        size_t added = 0;
        for (const char *p = fresh; *p != '\0'; p++)
            if (*p == '\n')
                added++;
        if (added > 0 && g_training_cache != NULL && g_training_cache[0] != '\0')
          {
            int fd = open (g_training_cache, O_WRONLY | O_CREAT | O_APPEND,
                           0600);
            if (fd >= 0)
              {
                if (write (fd, fresh, fl) != (ssize_t) fl)
                    printf ("  avertissement : append partiel du cache\n");
                close (fd);
              }
          }
        printf ("  /db sync : %zu nouvel(s) enregistrement(s) ajout\u00e9(s) au cache %s\n",
                added, g_training_cache != NULL ? g_training_cache : "?");
      }
    else if (strcmp (sub, "count") == 0)
      {
        /* real counter from the db translator when mounted */
        const char *req = "{\"status\": true}";
        if (write_root_line (g_db, req, strlen (req)) == 0)
          {
            char resp[8192];
            if (read_root (g_db, resp, sizeof resp) >= 0)
              {
                double n = 0;
                resp[strcspn (resp, "\r\n")] = '\0';
                if (inf_json_num_field (resp, "training_data", &n) == 0)
                    printf ("  /db: %.0f enregistrement(s) dans training_data\n",
                            n);
              }
          }
        static char cache[4 * 1024 * 1024];
        ssize_t n = load_training_cache (cache, sizeof cache);
        size_t total = 0;
        if (n > 0)
            for (const char *p = cache; *p != '\0'; p++)
                if (*p == '\n')
                    total++;
        printf ("  %zu enregistrement(s) d'entraînement (cache local de /db)\n",
                total);
      }
    else
        printf ("  usage: /db status | /db search MOT... | /db list [N] | /db count | /db sync\n"
                "         /db put [table] <titre> <contenu...> | /db get [table]\n");
}

/* hf_train — /entrainement hf://... [dir]: download every file of the
   hf:// repo into localdir (default ./data, like `hf sync ./data hf://…`),
   then feed the content of each file through the neuron translator and
   store {input, output, neuron} records in /db + the local cache. */
static void hf_train_impl (const char *hfurl, const char *localdir);
static void
hf_train (const char *hfurl, const char *localdir)
{
    hf_train_impl (hfurl, localdir);
    release_ephemeral_neuron ();
}
static void
hf_train_impl (const char *hfurl, const char *localdir)
{
    char kind[16], owner[256], repo[256], prefix[1024];
    if (!inf_hf_parse (hfurl, kind, sizeof kind, owner, sizeof owner,
                       repo, sizeof repo, prefix, sizeof prefix))
      {
        printf ("  URL hf:// invalide (attendu: hf://buckets|datasets|models/<owner>/<repo>[/prefix])\n");
        return;
      }
    char q[2100];
    char cmd[4400];
    shell_quote (q, sizeof q, localdir);
    snprintf (cmd, sizeof cmd, "mkdir -p %s", q);
    if (system (cmd) != 0)
      {
        printf ("  impossible de créer %s\n", localdir);
        return;
      }

    static char llms[16][32];
    int nllm = 0;
    unsigned in_size = 0;
    train_neurons_or_die (llms, &nllm, &in_size);
    if (nllm == 0)
        return;

    long status;
    char *tree = hf_fetch_list (hfurl, &status);
    if (tree == NULL)
        return;
    size_t n = inf_json_array_count (tree);
    size_t nfiles = 0, nrec = 0;
    printf ("  /entrainement de %s vers %s (%zu entrée(s)), via %d neurone(s)\n",
            hfurl, localdir, n, nllm);
    for (size_t i = 0; i < n && i < 200; i++)
      {
        char obj[4096];
        if (inf_json_array_object (tree, i, obj, sizeof obj) == 0)
            break;
        char path[1024] = "", type[32] = "";
        (void) inf_json_str_field (obj, "path", path, sizeof path);
        (void) inf_json_str_field (obj, "type", type, sizeof type);
        if (!inf_hf_path_match (prefix, path))
            continue;
        if (strcmp (type, "file") != 0 || !path_safe (path))
            continue;
        char resolve[2048];
        if (inf_hf_resolve_url (hfurl, path, resolve, sizeof resolve) == 0)
            continue;
        char *body;
        size_t blen;
        long fstatus;
        if (fetch_url (resolve, &fstatus, &body, &blen) != 0)
            continue;
        print_http_status (fstatus);
        if (fstatus < 200 || fstatus >= 300)
          {
            free (body);
            continue;
          }
        /* local copy under localdir (path traversal rejected by path_safe) */
        char lp[4200];
        snprintf (lp, sizeof lp, "%s/%s", localdir, path);
        char *slash;
        for (slash = lp + strlen (localdir); *slash != '\0'; slash++)
            if (*slash == '/' && slash[1] != '\0')
              {
                *slash = '\0';
                mkdir (lp, 0755);
                *slash = '/';
              }
        int fd = open (lp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0)
          {
            size_t off = 0;
            while (off < blen)
              {
                ssize_t wn = write (fd, body + off, blen - off);
                if (wn <= 0)
                    break;
                off += (size_t) wn;
              }
            close (fd);
          }
        char text[262144];
        inf_html_to_text (text, sizeof text, body);
        free (body);
        if (text[0] != '\0')
            nrec += train_text (resolve, fstatus, text, llms, nllm, in_size);
        nfiles++;
        printf ("  [%zu/%zu] %s -> %s (%zu octets)\n", nfiles, n, path, lp,
                blen);
      }
    free (tree);
    printf ("  /entrainement terminé: %zu fichier(s), %zu enregistrement(s) "
            "dans /db\n", nfiles, nrec);
}
