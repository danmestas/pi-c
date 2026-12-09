/* pic's terminal UI: the event loop, transcript, footer and commands.
 *
 * Output model: everything finished is committed once to the terminal's
 * scrollback (render.h); the live area at the bottom holds the reply being
 * streamed, a running tool call, the status line, queued messages, the
 * editor and the footer. A reply that fails mid-stream is only ever in the
 * live area, so dropping it leaves no trace. Requests run as a child
 * `pic --json --commands ... ask` (Pi's RPC command lines on its stdin: steer,
 * follow_up, clear_queue, abort; events on its stdout, notices on its stderr).
 * Esc sends abort; SIGINT, which pic also turns into a clean cancel, is the
 * fallback. A "!" command runs as `pic bash`, which journals it. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cred.h"
#include "input.h"
#include "pic.h"
#include "platform.h"
#include "sqlite3.h"
#include "tui/editor.h"
#include "tui/remote.h"
#include "tui/atfile.h"
#include "tui/clipboard.h"
#include "tui/fuzzy.h"
#include "tui/image.h"
#include "tui/markdown.h"
#include "tui/modelpanel.h"
#include "tui/panel.h"
#include "tui/render.h"
#include "tui/term.h"
#include "tui/theme.h"
#include "tui/themes.h"
#include "tui/transcript.h"
#include "tui/keymap.h"
#include "tui/tui.h"
#include "tui/view.h"
#include "tui/viewport.h"
#include "tui/width.h"

static void cl_proc_end(long long id, int exit_code, int sig);

/* A prompt template or skill as get_commands lists it. */
typedef struct {
    char *name, *description, *hint;
} tui_command;
typedef struct {
    tui_command *v;
    size_t n;
} tui_commands;

#define BOLD "\x1b[1m"
#define RESET "\x1b[0m"
/* Pi's theme tokens (tui/theme.h) where the colours used to be hard-coded. */
#define DIM tui_fg(TUI_T_DIM)
#define CYAN tui_fg(TUI_T_ACCENT)
#define GREEN tui_fg(TUI_T_SUCCESS)
#define RED tui_fg(TUI_T_ERROR)
#define YELLOW tui_fg(TUI_T_WARNING)
#define MAX_QUEUED 16

typedef struct {
    char *buf;
    size_t len, cap;
} app_text;

static int text_add(app_text *t, const char *s, size_t n) {
    if (t->len + n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap : 256;
        char *grown;
        while (cap < t->len + n + 1) {
            cap *= 2;
        }
        if (!(grown = realloc(t->buf, cap))) {
            return -1;
        }
        t->buf = grown;
        t->cap = cap;
    }
    memcpy(t->buf + t->len, s, n);
    t->len += n;
    t->buf[t->len] = '\0';
    return 0;
}

static void text_clear(app_text *t) {
    t->len = 0;
    if (t->buf) {
        t->buf[0] = '\0';
    }
}

/* A call a codemode script made (its parentToolCallId is the block's): one line of the block. */
typedef struct {
    char id[128];
    char *what; /* the tool and its arguments, cut for the row */
    int state;
    long start_ms, ms;
} nestcall;

/* An image returned by a tool call, held until the block commits. */
typedef struct {
    unsigned char *data;
    size_t len;
    char *mime;
    char *filename;
} tool_img;

/* A tool call: shown as a block from its start until it is committed. */
typedef struct {
    char id[96], name[32];
    char *title, *diff, *output, *content; /* content: write's text, codemode's script */
    char *calls;                           /* codemode: its calls' lines, from nested */
    nestcall *nested;
    int nnested;
    tool_img *imgs;
    int nimgs;
    int state;
    long start_ms, took_ms;
} toolblk;

/* A child pic process: a request (events) or a short command (output). */
typedef struct {
    pid_t pid;
    int in;       /* a request's command pipe (Pi's RPC lines); -1 when it takes none */
    int out, err; /* read ends; -1 once closed */
    app_text outbuf, errbuf;
    long long proc; /* its pic ps row; 0 when none */
} app_child;

/* A request child's row ends with it (pic ps). */
static void run_ended(app_child *c, int status) {
    if (c->proc > 0) {
        cl_proc_end(c->proc, WIFEXITED(status) ? WEXITSTATUS(status) : -1, WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        c->proc = 0;
    }
}

typedef struct {
    const pic_tui_options *o;
    int trust_override; /* -1: none, 0: --no-approve, 1: --approve; cleared by /trust */
    char model[160], conversation[64], name[128], pending_name[128];
    char conv_title[192]; /* the conversation's title, as pic sessions shows it, when it has no name */
    int title_guess;      /* conv_title is the first prompt's line until the request ends and pic says */
    long window;
    sqlite3 *db; /* in-memory, for reading JSON */
    sqlite3_stmt *get;
    tui_render *r;
    tui_editor *ed;
    tui_keys *keys;
    int cols, rows;
    /* the running request */
    app_child run;
    int working, interrupted, seen_end;
    app_text stream;          /* assistant text being streamed */
    app_text thinking;        /* its thinking, shown dimmed while it streams */
    size_t stream_off;    /* bytes of it already committed: always whole lines */
    int stream_fence;     /* inside a ``` block at stream_off */
    long stop_at;         /* the request was interrupted at this time (ms), 0: not */
    int stop_level;       /* signals sent so far: 1 SIGINT, 2 SIGTERM, 3 SIGKILL */
    char status[256];     /* retry / compaction notices */
    /* Tool calls of this reply, in order. A finished block stays here (live,
     * so ctrl+o can still expand it) until the next reply text or the end of
     * the request commits it; scrollback already printed cannot change. */
    toolblk *blocks;
    int nblocks;
    int retry_n, retry_max, retried; /* the running retry (attempt, of), and the last attempt run */
    long retry_delay, retry_at;      /* its delay (ms) and when it started */
    char branch[128];                /* the workspace's git branch, "" when none */
    int spin;
    /* tokens over this session of the UI */
    long long in, out, cache_read, cache_write, context;
    int expand_tools;
    /* Messages typed while a reply runs. Steering and follow-ups are the child's
     * (mirrored from its queue_update events, which is what is shown); queue holds
     * what it cannot take: /commands, and everything when it takes no commands. */
    char *steer_q[MAX_QUEUED], *follow_q[MAX_QUEUED];
    int nsteer, nfollow;
    char *sent_q[MAX_QUEUED]; /* sent over the pipe, not yet answered: lost if the child exits first */
    int nsent;
    char *queue[MAX_QUEUED];
    int nqueue;
    int skip_user;    /* the next user message event is the request's own, already shown */
    /* The continued conversation's request a crash left unfinished (its key),
     * offered to resume (Enter) or drop (Esc); "" when none. */
    char unfinished[96], unfinished_model[200];
    int resuming; /* the child finishes the unfinished request */
    /* The swap prompt: a reply was refused for its key (the child's
     * key_failure event) and its request left unfinished. pending: the event
     * came, the prompt shows once the child has gone; on: it is offered
     * (s, m, w, l, Esc, and Enter as for any unfinished request). */
    struct {
        int pending, on;
        char request[96], provider[PIC_CRED_PROVIDER_CAP], label[PIC_CRED_LABEL_CAP], other[PIC_CRED_LABEL_CAP], offers[8];
        int state, status;
        long long until;     /* a limit lifts (ms since the epoch) */
        long long wait_until; /* w: the request resumes then */
    } kp;
    /* The footer's key segment ("second") and warning, read now and then. */
    char key_seg[48], key_alert[96];
    long key_seg_at;
    /* --key: the label this run gives its provider's requests, and that
     * provider; a choice in /key or the swap prompt replaces it. */
    char key_run[PIC_CRED_LABEL_CAP], key_run_provider[PIC_CRED_PROVIDER_CAP];
    int compacting; /* the child is /compact's: it ends with no agent_end, its refusal on stderr */
    int finishing;    /* its last reply is in: the child is about to settle, so new messages wait for the next request */
    int clear_sent, clear_notice; /* a clear_queue is out; say what was restored when it answers */
    int abort_sent;   /* Esc sent abort over the pipe: SIGINT is the next rung */
    double cost;      /* the session's cost so far, when usage events carry one */
    long top_rows; /* fullscreen: after the next draw, scroll the view up this many rows (show_from_top) */
    long ctrl_c_at; /* a Ctrl-C armed quitting at this time (ms): a second within QUIT_WINDOW_MS quits */
    long d_at;        /* a Ctrl+D on an empty editor was pressed at this time (ms): a second within QUIT_WINDOW_MS quits */
    /* Ctrl+R: reverse search through the editor's history */
    struct {
        int on, fail; /* open; the query has no match (the last one shown stays) */
        char q[256];
        long at;      /* the history entry shown, -1: none */
    } hs;
    /* /resume picker, /trash's of deleted conversations (pick_trash: enter restores), and /archived's
     * of archived ones (pick_archived: a unarchives) */
    char **pick_ids, **pick_rows;
    char *pick_mark; /* rows marked with space, deleted together by d */
    unsigned char *pick_portal; /* 1 when row is a resumable/live portal */
    int npick, pick_at, picking, pick_trash, pick_archived;
    char pick_filter[64]; /* what / typed in the picker: only the rows with it are listed */
    int pick_filtering;   /* keys type into pick_filter */
    int pick_all;         /* Tab: the conversations of every folder */
    char *pick_all_cache; /* pic sessions --all --json, fetched when Tab turned the view on */
    char **pick_ws;       /* with pick_all: each row's folder, NULL for this one */
    char pick_msg[320];     /* what the last d or u did, under the picker's title */
    char **pick_undo;       /* what the last d deleted, for u */
    int npick_undo;
    /* the model picker */
    char **mp_models, **mp_names, **mp_search;
    char **mp_price;  /* "$3/$15", or "" */
    char **mp_status; /* the key's mark and where the list came from ("key refused", "from proxy"), or "" */
    char **mp_key;    /* the key the model uses ("second", "work by rule"), "" with no key */
    int *mp_avail;    /* its provider has a key */
    int *mp_warn;     /* that key failed: refused, out of credit or rate-limited */
    long *mp_window;
    size_t *mp_order, mp_n;
    int nmodels, mp_open, mp_sel, mp_portal;
    int mp_all; /* the list holds models with no key too (the picker's) */
    tui_mview mpv;   /* the picker's box or dock as last drawn (tui/modelpanel.h) */
    char *mp_recent[10]; /* the models used lately, the latest first */
    size_t mp_nrecent, mp_lead; /* how many; the suggestions' first rows: current, default, recent */
    int mp_remember; /* rememberModel as the picker opened: what Enter says it does */
    /* /model's "Add an endpoint": the form's step (EP_*), the field being typed, what was typed
     * before it, and the key while the store opens */
    int ep;
    char ep_field[1024], ep_name[40], ep_url[256], ep_key[1024], ep_user[256], ep_err[256];
    size_t ep_len;
    int ep_basic; /* the credential is a user (ep_user) and password (ep_key) for HTTP Basic */
    int told_remember; /* the line saying new conversations start on the model has been shown */
    int told_model;    /* the line under the banner saying why this model has been shown */
    int header_shown;  /* startup_header + warn_flush have been shown in the parent transcript */
    int quiet_commit;  /* buffer commits into a->tr without rendering to screen yet */
    int kp_model; /* m at the swap prompt: the model chosen next takes the refused message */
    char *last_msg; /* the last message sent, for a refused one to go to another model */
    char mp_filter[128], default_model[160];
    app_child refresh; /* the background catalog refresh */
    int refreshing;
    app_child keychk; /* the background free check of keys: pic auth status --refresh */
    int keychk_on, keychk_more; /* running; an all-keys check wanted when it ends */
    char *key_held;             /* a message that looked like an API key, held once for a second Enter */
    struct {
        char provider[PIC_CRED_PROVIDER_CAP], label[PIC_CRED_LABEL_CAP];
    } sv[16];                   /* keys just saved, to be checked in turn */
    int nsv, sv_run;            /* how many wait (the first runs now when sv_run) */
    unsigned lg_shape_hash;     /* the pasted key a shape warning was given for (0: none) */
    long keychk_at, keychk_limit_ms; /* when it started; when to stop waiting for it */
    tui_commands skl; /* skills (names without "skill:"): /skill:name ARGS goes to the request as typed */
    tui_commands tpl; /* prompt templates: /name ARGS goes to the request as typed */
    /* the slash menu */
    int menu_sel;
    char menu_dismissed[512];
    /* the @file menu: the typed token it was listed for, and the list */
    char at_key[520];
    atfile_item at_items[5];
    size_t at_n;
    int at_valid;
    char *last_reply; /* for /copy and ctrl+x */
    int quit;
    int links;        /* TUI_LINKS_*: how the terminal shows links */
    int press_x, press_y; /* where the left button went down (fullscreen) */
    int link_x, link_y;   /* the last link click: where, and when (ms) */
    long link_at;
    char title[320];  /* the terminal title last written */
    long esc_at;      /* an Escape on an empty editor was pressed at this time (ms): a second one opens /tree */
    /* a "!" or "!!" command the user ran: its output is drawn live, then committed */
    struct {
        app_child c; /* pic bash: its events are the output so far, then Pi's bash response */
        int running, cancelled, no_context, kill_level, got_resp, exit_code, has_exit;
        char *cmd, *live, *final;
        long kill_at;
    } bash;
    /* the thinking level: "" means the saved default (see effective_level) */
    char think_level[16];
    char lvl_for[160];                       /* the model lvls was worked out for */
    const char *lvls[PIC_THINKING_LEVELS];   /* its supported levels, lowest first */
    int nlvl;
    char level[16];                          /* the level requests use ('' when the model has none) */
    int hide_thinking;
    /* The settings panel (tui/panel.h): a layer of its own over whatever else is open, which it never
     * touches; the list as get_settings last answered, re-read now and then while open. back: the row a
     * picker opened from it was on, to come back to when that picker closes. */
    struct {
        int on;
        tui_panel p;
        tui_settings l;
        long at; /* the list was last asked for then (ms) */
        char back[64];
    } sp;
    /* /auth: every key and sign-in in the settings panel's frame (tui/panel.h), its rows built here from
     * what pic knows of each; rebuilt while open as checks answer. confirm: the row d asked to remove. */
    struct {
        int on;
        tui_panel p;
        tui_settings l;
        long at;
        char head[400], confirm[200];
        char bind[200], text[PIC_CRED_RULE_CAP]; /* b, e, or u: the row being typed for, and what is typed */
        char mode;                                /* 'b' a pattern, 'e' an expiry, 'u' a budget cap */
        pic_cred_rule *rules;                     /* keyFor:PATTERN, read with the rows */
        int nrules;
        pic_cred_spend *spend; /* cached per-credential local spend from picu_workspace */
        int nspend;
        long spend_at;
    } au;
    /* /mcp: the MCP servers in the same frame, rows from get_mcp_servers; while busy, a `pic mcp list`
     * child connects each one and the rows are read again as it goes. confirm: the row d asked to
     * remove; server: the server whose tools the rows are (Enter on it), "" for the servers. */
    struct {
        int on, busy;
        tui_panel p;
        tui_settings l;
        long at;
        char head[300], confirm[200], server[200];
        app_child c;
    } mc;
    /* /agents: live and recent subagents pushed via subagent_update events, with inline steer/queue,
     * stop, first-writer-wins permission approval/denial, and a persistent live HUD cache. Zero polling timers. */
    struct {
        int on;
        tui_panel p;
        tui_settings l;
        char head[300];
        char steer_id[65];
        char steer_buf[512];
        size_t steer_len;
        int steer_queue;
        int running, perm;
        struct ag_hud_entry {
            char id[65];
            char parent_session[64];
            char kind[16];
            char harness[64];
            char transport[16];
            char context_mode[16];
            char title[160];
            char state[24];
            char active_tool[180];
            char perm_title[256];
            int tool_count;
            long long started_ms;
            long long updated_ms;
            long start_mono_ms;
            double cost_usd;
            int has_cost;
            long long ctx_used;
            long long ctx_size;
        } hud[16];
        int hud_n;
    } ag;
    /* Interactive Portal Mode: dedicated viewport/transcript isolated from parent a->tr,
     * wired live to a subagent/subharness via subagent_update push events. */
    struct {
        int on;
        int standalone; /* 1 when started via `pic --harness NAME` or `pic --portal ID` without parent */
        int live;       /* 1 when a live worker process is currently attached */
        int resumable;  /* 1 when persisted ACP session can be resumed */
        char id[65];
        char kind[16];
        char harness[64];
        char transport[16];
        char context_mode[16];
        char perm_mode[24];
        char model[160];
        char effort[64];
        char available_models[1024];
        char available_efforts[256];
        char title[160];
        char state[24];
        char active_tool[180];
        char perm_title[256];
        char error[256];
        int tool_count;
        double cost_usd;
        int has_cost;
        long long ctx_used;
        long long ctx_size;
        char quota_json[PIC_CRED_WINDOWS_CAP];
        long long started_ms;
        tui_transcript *tr;
        app_text stream;
        app_text thinking;
        char live_tool_title[180];
        char live_tool_status[32];
        int live_tool_on;
        char *queued[MAX_QUEUED];
        int nqueued;
        char *saved_draft;
        char *saved_last_reply;
        int last_blank;
        long turn_t0;
        int cancelled;
    } pt;
    /* an overlay: /scoped-models, /thinking, /tree, /trust, /share, the theme picker */
    int ov;
    char ov_title[160], ov_hint[200], ov_filter[128];
    char **ov_label, **ov_id;
    unsigned char *ov_on;
    size_t *ov_order, ov_m;
    int ov_n, ov_sel;
    int rw_undone; /* the messages the chosen rewind undoes (this one and the newer ones) */
    int ov_artifacts; /* /share: the page goes to the artifact publisher, not a gist */
    char *ov_dest; /* /share: the publisher's address the overlay named */
    char *ov_data; /* /share: the page waiting for a yes; the login choice: its provider */
    /* /login in place: the step, its provider and method, the masked field, and the sign-in child */
    int lg, lg_oauth, lg_mcp, lg_mcp_nobrowser;
    char lg_provider[128], lg_field[2048], lg_key[1024], lg_pass[512];
    char lg_label[PIC_CRED_LABEL_CAP]; /* the swap prompt's l: the refused key's label, stored again under it; "": the provider's own */
    size_t lg_len;
    char lg_url[2048], lg_code[64], lg_msg[256], lg_err[256];
    long lg_cancel_ms; /* when Esc asked the sign-in to stop; -1 once it was killed */
    int lg_request, lg_after; /* the passphrase is for a held request (AFTER_*): lg_pending and its images */
    char *lg_pending;
    tui_attachment *lg_pending_img;
    size_t lg_pending_n;
    app_child lg_child;
    /* /rc: the phones paired through the relay, and a pairing in a child (pic remote pair --pipe) */
    tui_remote rc_info;
    app_child rc_child;
    int rc_pairing, rc_stage, rc_confirm, rc_ndev, rc_running;
    int rc_ssh;  /* /rc ssh: the ssh page, nothing of the relay */
    int rc_view; /* RC_MAIN, or RC_DEVICES or RC_QR behind their keys */
    int rc_direct; /* /rc devices or /rc qr: Esc there closes, rather than going back to /rc */
    int rc_copied; /* how the link reached a clipboard: COPY_* */
    int rc_auto; /* /rc with no phone paired went straight to pairing: Esc there closes */
    char rc_link[2048]; /* the phone page's address for this conversation, "" with no phone paired */
    long rc_cancel_ms;
    char rc_after;    /* the key that waits for the store's passphrase */
    char rc_url[1024], rc_qr_url[1024], rc_pair_code[16], rc_copy_msg[96], rc_name[80], rc_code[16], rc_note[300];
    char rc_dev[8][36], rc_devname[8][80], rc_devseen[8][40];
    /* pic remote, started here detached (/rc): restarted if it crashes while this runs */
    pid_t rcp_pid;
    int rcp_want, rcp_crashes;
    long rcp_restart_at, rc_status_at;
    char rc_state[64], rc_relay[256], rc_err[256], rc_agent[16];
    int rc_stale; /* the running pic remote runs an older pic than the one installed */
    int rc_on, rc_devices, rc_attempts;
    int rc_watch;           /* phones showing this conversation now (pic remote's status) */
    char rc_watch_name[48]; /* the first one's name */
    long rc_retry_ms;
    char rc_origin[8][48], rc_oname[8][80]; /* remote:DEVICE to the phone's name, for "from NAME:" */
    int rc_norigin;
    long rc_names_at;
    /* following this conversation while idle (pic attach): a request from elsewhere, a phone's,
     * shows here, and a message typed meanwhile goes to it through the inbox */
    app_child fw;
    int fw_on, ext_running;
    char fw_conv[64];
    long fw_retry_at;
    char *ext_sent[8]; /* steers sent to it from here, whose user message is not shown twice */
    /* loops, monitors and goals of this conversation, as get_wakes last said (its fire: true fires
     * what is due in the journal: this interface is one of the processes that keep time) */
    struct app_wake {
        char name[16], kind[12], state[12], why[160], prompt[96];
        long long every, due, fires, rounds, max_rounds;
        double cost;
        int late, waiting, asking;
    } wk[8];
    /* A newer pic installed over this one (up_tick): its file as it was at start, and the stamp last seen. */
    int ft_hit[6];        /* where the footer's model, thinking level and key were drawn (start, end columns; -1: not drawn) */
    int rc_x;             /* the footer's "/rc" starts at this column; -1: not drawn (a click there opens /rc) */
    char up_exe[PATH_MAX], up_stamp[128], up_seen[128];
    long up_next, up_since;
    long up_kick;         /* when pic update --auto is next started (monotonic ms) */
    int up_ready;         /* the notice is up, for good */
    int up_want;          /* /restart: 1 waits for the reply to end; the loop then quits and restarts */
    int restart;          /* the loop ended to start the new pic on this conversation */
    char wk_asked[8][16]; /* the wakes whose OK was asked for here already (OV_APPROVE) */
    char ask_shown[16][24];  /* the asks (get_asks) put to the person here already (OV_ASK) */
    char ask_kind[16];       /* the open OV_ASK's: confirm, select or input */
    long ask_at;             /* when the asks were read (monotonic ms) */
    char perm[16], perm_conv[64]; /* perm_conv's permission mode (get_permission_mode), read with the asks */
    char perm_next[16];      /* a mode the next request gives its conversation (--permission-mode, /permissions) */
    int wk_n, wk_seen;    /* wk_seen: the list has been read once, so a change is news */
    long wk_at;           /* when it was read (monotonic ms) */
    long long wk_skew;    /* the wakes' clock less this monotonic one */
    char wk_conv[64];     /* the conversation it was read for */
    int next_sent;
    /* /tree: the entry chosen (and a conversation that ends there) while Pi's
     * "Summarize branch?" is asked; custom: the editor's next line is the
     * summary's instructions */
    char branch_at[32], branch_sess[64];
    int branch_custom;
    /* fullscreen (Pi's tuiMode and fullscreen* settings) */
    int copy_on_select;
    tui_wheel wheel;
    char flash[64];   /* a short confirmation in the status row ("Copied!") */
    long flash_until;
    /* the mouse: mouse_on is the setting or /mouse for this session; a right click releases it to the
     * terminal until the next key or focus-in (tui/term.h tracks it) */
    int mouse_on, mouse_released;
    const char *released_why; /* the status row while released; NULL: MOUSE_RELEASED */
    unsigned focus_in;   /* the focus-in reports seen */
    /* Pi's themes and keybindings (tui/theme.h, tui/keymap.h) */
    tui_themeset themes;
    tui_theme system_theme;
    int has_system_theme;
    tui_term_palette last_palette; /* the probed palette last turned into system_theme */
    char theme_cli[64];  /* --theme: for this run, until a theme is chosen in /settings */
    char theme_prev[64]; /* the theme before the picker previewed others */
    tui_keymap *km;
    char *startup_warn;  /* problems found loading them at start, shown once the header is */
    tui_transcript *tr;  /* what was committed, to draw again when Ctrl+O or Ctrl+T changes it */
    int last_blank;      /* the last line committed was empty */
    /* the terminal's answers (tui/term.h) */
    long probe_until;    /* replies are expected until then; 0 once DA1 came or the window closed */
    unsigned reply_seq;  /* the decoder's reply count last acted on */
    long turn_t0;        /* when the running request started */
    int done_kind;       /* the request ended waiting for the user: 1, or 2 when it failed; 0 otherwise */
    int skill_commands;  /* enableSkillCommands setting cache */
    int show_progress;   /* terminal.showTerminalProgress setting cache */
    int prog_status_on;  /* terminal supports OSC 7501 Program Status Protocol (probed or Rex) */
    int prog_done_shown; /* last OSC 7501 status was done or error; clear to idle on user activity */
    int show_images;     /* terminal.showImages setting cache */
    int img_proto;       /* detected TUI_IMG_* protocol */
    int cell_w, cell_h;  /* terminal cell pixel dimensions */
    size_t skip_user_imgs; /* number of leading user images already committed for the active request */
    char tree_filter[16]; /* active /tree filter mode */
} app;

/* How long a stopping request gets after SIGINT before SIGTERM, and after
 * that before SIGKILL. It normally exits at once; the margin is for a slow
 * disk or a loaded machine, where recording the cancellation can take
 * seconds and is worth waiting for. */
#define STOP_GRACE_MS 10000
/* Quitting under a running request waits this long for it to finish its cancel, then leaves it to. */
#define QUIT_WAIT_MS 2000
/* Claude Code: Ctrl+D on an empty editor exits only when pressed twice within this long. */
#define QUIT_WINDOW_MS 800

enum { OV_NONE, OV_SCOPED, OV_THINKING, OV_TREE, OV_TRUST, OV_SHARE, OV_SUMMARY, OV_THEME, OV_FORK, OV_LOGIN, OV_LOGIN_PROVIDER,
       OV_REWIND, OV_REWIND_MODE, OV_REWIND_CONFIRM, OV_REMOTE, OV_WAKES, OV_APPROVE, OV_ASK };
/* /login's steps after the overlays: a key, the store's passphrase (new, and again), a sign-in. */
enum { LG_NONE, LG_KEY, LG_PASS, LG_PASS_NEW, LG_PASS_AGAIN, LG_WAIT, LG_OFFER };

static volatile sig_atomic_t resized;
static volatile pid_t child_pid; /* the running request, for on_crash and stop_check */
static int wake_pipe[2] = {-1, -1};

static long now_ms(void) { return (long)(pic_platform_get()->mono_ns() / 1000000); }
static void key_footer(app *a);
static void up_restart_ask(app *a);
static void wk_mark(const app *a, char *out, size_t cap);
static void ag_mark(app *a, char *out, size_t cap);
static void ag_build(app *a);
static void ag_fetch_counts(app *a);
static int ag_has_running(const app *a);
static void ag_hud_lines(app *a, tui_lines *tail, const char *spinner);
static void ag_on_update(app *a, const char *ev);
static int portal_open(app *a, const char *id, int in_panel);
static int portal_open_start(app *a, const char *id, int standalone);
static int portal_ensure_live(app *a);
static void startup_header(app *a);
static void warn_flush(app *a);

static void ensure_header(app *a) {
    if (!a->header_shown) {
        a->header_shown = 1;
        startup_header(a);
        warn_flush(a);
    }
}

static int portal_spawn_and_open(app *a, const char *harness, const char *perm_override, int standalone);
static void portal_close(app *a);
static void portal_command(app *a, const char *arg);
static void ag_to_command(app *a, const char *arg);
static void portal_free(app *a);
static void portal_draw_dock(app *a, tui_lines *tail, int *crow, int *ccol, const char *spinner);
static void portal_draw_live(app *a, tui_lines *live, int budget, const char *spinner);
static int portal_handle_key(app *a, const tui_key *k);
static void portal_submit(app *a, const char *msg, int interrupt, const tui_attachment *images, size_t nimages);
static int portal_configure(app *a, const char *model, const char *thinking, const char *perm_mode);
static size_t pt_csv_split(const char *csv, char *copy, size_t copy_cap, const char **items, size_t max_items);
static void portal_open_models(app *a);
static void portal_cycle_model(app *a, int dir);
static void portal_cycle_effort(app *a);
static void ag_drain_push(app *a);
static char *jsql(app *a, const char *sql, const char *doc);
static void ag_sanitize_1line(const char *src, char *out, size_t cap, size_t max_cols);
static char *ag_sanitize_ml_alloc(const char *src);
static void pt_notice(app *a, const char *style, const char *fmt, ...);
static const char *perm_shown(const app *a);
static const char *wk_word(const char *kind);
static const char *wk_Word(const char *kind);

static void on_winch(int sig) {
    (void)sig;
    resized = 1;
    if (wake_pipe[1] >= 0) {
        ssize_t n = write(wake_pipe[1], "w", 1);
        (void)n;
    }
}

/* With hooks configured: `pic hooks end other` with this interface's
 * PIC_HOOK_OWNER, made ready at start so stop_check runs it with
 * no allocation. */
static pic_host_exec stop_exec;
/* The same for a quit that leaves its request running: `pic hooks end prompt_input_exit`. */
static pic_host_exec quit_exec;

/* Milliseconds on the monotonic clock; async-signal-safe, for the quit watcher. */
static long qr_now(void) {
    struct timespec t;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* A detached watcher for a request the terminal left running on quit: it gets SIGTERM after GRACE and
 * SIGKILL after twice that if it has not let go, so a request that ignores SIGINT cannot hold the
 * conversation for good. It outlives the terminal and needs no tty. LIFE and ERR are the read ends of
 * the request's output pipes: the watcher drains both (so the request never blocks on a full pipe), and
 * end of file on LIFE says the request has exited, so a pid the system has since given to another
 * process is never signalled. Only async-signal-safe calls after the fork. */
static void quit_reaper(pid_t pid, int life, int err, long grace_ms) {
    pid_t w;
    sigset_t all, saved;
    sigfillset(&all);
    (void)sigprocmask(SIG_BLOCK, &all, &saved);
    w = fork();
    if (w != 0) {
        (void)sigprocmask(SIG_SETMASK, &saved, NULL);
        return;
    }
    {
        sigset_t none;
        int null = open("/dev/null", O_RDWR);
        char sink[4096];
        long start, now;
        int termed = 0;
        (void)signal(SIGHUP, SIG_IGN);
        (void)setsid();
        sigemptyset(&none);
        (void)sigprocmask(SIG_SETMASK, &none, NULL);
        if (null >= 0) {
            (void)dup2(null, STDIN_FILENO);
            (void)dup2(null, STDOUT_FILENO);
            (void)dup2(null, STDERR_FILENO);
        }
        /* Hold nothing else of the terminal's: the request's stdin among them, so it sees end of file.
         * The terminal opens few files; 1024 covers them. */
        for (int fd = 3; fd < 1024; fd++) {
            if (fd != life && fd != err) {
                (void)close(fd);
            }
        }
        start = qr_now();
        while ((now = qr_now()) - start < 2 * grace_ms + 1000) {
            struct pollfd p[2] = {{life, POLLIN, 0}, {err, POLLIN, 0}};
            if (life < 0 && kill(pid, 0) != 0) {
                _exit(0); /* no pipe to watch: the pid alone, as before */
            }
            if (poll(p, 2, 50) > 0) {
                if (p[0].revents) {
                    ssize_t n = read(life, sink, sizeof sink);
                    if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                        _exit(0); /* end of file: the request has exited */
                    }
                }
                if (p[1].revents) {
                    ssize_t n = read(err, sink, sizeof sink);
                    if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                        (void)close(err);
                        err = -1;
                    }
                }
            }
            /* The request leads its own group (it called setsid): signal the group, as pic ps --kill
             * does, so its tools go with it. kill with a negative pid is async-signal-safe. */
            now = qr_now() - start;
            if (now >= 2 * grace_ms && termed < 2) {
                (void)kill(-pid, SIGKILL); /* once: the group is gone after it */
                termed = 2;
            } else if (now >= grace_ms && termed < 1) {
                (void)kill(-pid, SIGTERM);
                termed = 1;
            }
        }
        _exit(0);
    }
}

/* Crashed: the terminal is put back, and a running request is cancelled
 * (pic finishes the cancel on its own; it ignores a reader that went away).
 * Nothing forks here: a crash can leave the allocator locked, and fork()
 * takes its locks. */
static void on_crash(int sig) {
    pid_t run = child_pid;
    if (run > 0) {
        (void)kill(run, SIGINT);
    }
    tui_term_restore();
    (void)signal(sig, SIG_DFL);
    (void)raise(sig);
}

/* Terminated or hung up: noted here, acted on by stop_check. On macOS a
 * fork() in a handler that interrupted malloc() crashes or deadlocks, and
 * ending the conversations forks. */
static volatile sig_atomic_t stop_signal;

static void on_stop(int sig) {
    stop_signal = sig;
    if (wake_pipe[1] >= 0) {
        ssize_t n = write(wake_pipe[1], "s", 1);
        (void)n;
    }
}

/* After a noted SIGTERM, SIGHUP or SIGQUIT: what on_crash does, and with
 * hooks a detached process ends the conversations (SessionEnd) once the
 * cancelled request has let the journal go; then pic dies of the signal. */
static void stop_check(void) {
    int sig = stop_signal;
    pid_t run = child_pid;
    if (!sig) {
        return;
    }
    if (run > 0) {
        (void)kill(run, SIGINT);
    }
    tui_term_restore();
    pic_host_exec_start(&stop_exec, run);
    (void)signal(sig, SIG_DFL);
    (void)raise(sig);
}

/* ---- JSON (through SQLite) -------------------------------------------- */

/* json_extract(doc, path) as a malloc'd string, or NULL. */
static char *jget(app *a, const char *doc, const char *path) {
    char *out = NULL;
    sqlite3_bind_text(a->get, 1, doc, -1, SQLITE_STATIC);
    sqlite3_bind_text(a->get, 2, path, -1, SQLITE_STATIC);
    if (sqlite3_step(a->get) == SQLITE_ROW && sqlite3_column_type(a->get, 0) != SQLITE_NULL) {
        const char *t = (const char *)sqlite3_column_text(a->get, 0);
        out = t ? strdup(t) : NULL;
    }
    sqlite3_reset(a->get);
    sqlite3_clear_bindings(a->get);
    return out;
}

static int jget_has(app *a, const char *doc, const char *path) {
    char *s = jget(a, doc, path);
    free(s);
    return s != NULL;
}

/* Whether DOC's PATH is the string WANT. */
static int jget_is(app *a, const char *doc, const char *path, const char *want) {
    char *s = jget(a, doc, path);
    int is = s && strcmp(s, want) == 0;
    free(s);
    return is;
}

static long long jnum(app *a, const char *doc, const char *path) {
    char *s = jget(a, doc, path);
    long long v = s ? strtoll(s, NULL, 10) : 0;
    free(s);
    return v;
}

/* ---- asking: components and core state, through the command surface ----- */

/* The interface reaches components and the user's state only by asking
 * commands (pic_tui_options.ask, Pi's RPC shapes with pic's own commands), so
 * it stays a client: what it asks, any RPC client can ask. */
static const app *cl_app;
static sqlite3 *cl_db; /* JSON work on the answers */

static void cl_quote_to(sqlite3_str *t, const char *s) {
    sqlite3_str_appendchar(t, 1, '"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') {
            sqlite3_str_appendchar(t, 1, '\\');
            sqlite3_str_appendchar(t, 1, (char)*p);
        } else if (*p < 0x20) {
            sqlite3_str_appendf(t, "\\u%04x", *p);
        } else {
            sqlite3_str_appendchar(t, 1, (char)*p);
        }
    }
    sqlite3_str_appendchar(t, 1, '"');
}

/* SQL over DOC (?1) and ARG (?2) giving one text value, malloc'd; NULL when none. */
static char *cl_sql(const char *sql, const char *doc, const char *arg) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (!cl_db && sqlite3_open(":memory:", &cl_db) != SQLITE_OK) {
        return NULL;
    }
    if (sqlite3_prepare_v2(cl_db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, doc ? doc : "", -1, SQLITE_STATIC);
        if (sqlite3_bind_parameter_count(q) > 1) {
            sqlite3_bind_text(q, 2, arg ? arg : "", -1, SQLITE_STATIC);
        }
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

/* json_extract(DOC, PATH), malloc'd; NULL when absent or null. */
static char *cl_get(const char *doc, const char *path) {
    return cl_sql("SELECT CASE WHEN json_valid(?1) THEN json_extract(?1, ?2) END", doc, path);
}

/* Asks TYPE with MEMBERS (more JSON object members, or ""): the answer's
 * data (malloc'd JSON; "null" when it has none), or NULL when it failed (the
 * error in ERR when it is not NULL). */
static char *cl_ask(const char *type, const char *members, char *err, size_t errcap) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *line, *res = NULL, *data = NULL, *ok;
    sqlite3_str_appendall(t, "{\"type\":");
    cl_quote_to(t, type);
    if (members && *members) {
        sqlite3_str_appendf(t, ",%s", members);
    }
    sqlite3_str_appendall(t, "}");
    line = sqlite3_str_finish(t);
    if (line && cl_app && cl_app->o->ask) {
        res = cl_app->o->ask(cl_app->conversation, cl_app->model, line);
    }
    sqlite3_free(line);
    ok = res ? cl_sql("SELECT json_extract(?1, '$.success')", res, NULL) : NULL;
    if (ok && strcmp(ok, "1") == 0) {
        data = cl_sql("SELECT coalesce(json_extract(?1, '$.data'), 'null')", res, NULL);
        data = data ? data : strdup("null");
    } else if (err && errcap) {
        char *e = res ? cl_get(res, "$.error") : NULL;
        (void)snprintf(err, errcap, "%s", e ? e : "pic could not answer");
        free(e);
    }
    free(ok);
    free(res);
    return data;
}

/* MEMBERS for cl_ask: "\"KEY\":VALUE" with VALUE quoted (NULL: null), malloc'd. */
static char *cl_member(const char *key, const char *value) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *r, *out;
    cl_quote_to(t, key);
    sqlite3_str_appendchar(t, 1, ':');
    if (value) {
        cl_quote_to(t, value);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    r = sqlite3_str_finish(t);
    out = r ? strdup(r) : NULL;
    sqlite3_free(r);
    return out;
}

/* Asks TYPE with up to three string fields (a NULL key ends them); the
 * answer's data, as cl_ask. */
static char *cl_ask3(const char *type, const char *k1, const char *v1, const char *k2, const char *v2, const char *k3,
                     const char *v3) {
    const char *k[3] = {k1, k2, k3}, *v[3] = {v1, v2, v3};
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *members, *data;
    for (int i = 0; i < 3 && k[i]; i++) {
        char *m = cl_member(k[i], v[i]);
        sqlite3_str_appendf(t, "%s%s", i ? "," : "", m ? m : "");
        free(m);
    }
    members = sqlite3_str_finish(t);
    data = cl_ask(type, members ? members : "", NULL, 0);
    sqlite3_free(members);
    return data;
}

/* The answer's field at PATH, malloc'd; NULL when it failed or has none. */
static char *cl_field(const char *type, const char *k1, const char *v1, const char *path) {
    char *data = cl_ask3(type, k1, v1, NULL, NULL, NULL, NULL), *v = data ? cl_get(data, path) : NULL;
    free(data);
    return v;
}

/* A setting's value (malloc'd), or NULL when unset. */
static char *cl_setting(const char *key) { return cl_field("get_setting", "key", key, "$.value"); }

/* Saves KEY (VALUE NULL removes it). 0 or -1. */
static int cl_setting_set(const char *key, const char *value) {
    char *data = cl_ask3("set_setting", "key", key, "value", value, NULL, NULL);
    free(data);
    return data ? 0 : -1;
}

/* Whether PATH (a real path) is trusted: 1, 0, or -1 undecided. */
static int cl_trust_get(const char *path) {
    char *v = cl_field("get_trust", "path", path, "$.trusted");
    int t = v ? atoi(v) : -1;
    free(v);
    return t;
}

static int cl_trust_effective(const char *path) {
    char *v = cl_field("get_trust", "path", path, "$.effective");
    int t = v ? atoi(v) : 0;
    free(v);
    return t;
}

static int cl_trust_set(const char *path, int trusted) {
    char *data = cl_ask3("set_trust", "path", path, "trusted", trusted ? "1" : "0", NULL, NULL);
    free(data);
    return data ? 0 : -1;
}

/* Calls FN for each string of the array at PATH in the answer of TYPE (no fields), until it returns nonzero. */
/* TYPE's reply, then SQL over it (?1 is the reply, ?2 PATH when given): fn gets each text in
 * the first column, until it returns nonzero. */
static int cl_each_sql(const char *type, const char *sql, const char *path, int (*fn)(void *ctx, const char *s), void *ctx) {
    char *data = cl_ask(type, "", NULL, 0);
    sqlite3_stmt *q = NULL;
    if (!data) {
        return -1;
    }
    if (cl_db && sqlite3_prepare_v2(cl_db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
        if (path) {
            sqlite3_bind_text(q, 2, path, -1, SQLITE_STATIC);
        }
        while (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0) && !fn(ctx, (const char *)sqlite3_column_text(q, 0))) {
        }
    }
    sqlite3_finalize(q);
    free(data);
    return 0;
}

static int cl_each(const char *type, const char *path, int (*fn)(void *ctx, const char *s), void *ctx) {
    return cl_each_sql(type, "SELECT value FROM json_each(?1, ?2) WHERE type = 'text'", path, fn, ctx);
}

/* Ctrl+P's scope, in cycling order. */
static int cl_scoped_each(int (*fn)(void *ctx, const char *pattern), void *ctx) {
    return cl_each("get_scoped_models", "$.patterns", fn, ctx);
}

/* Replaces the scope with PATTERNS (N 0 clears it). 0 or -1. */
static int cl_scoped_set(const char *const *patterns, size_t n) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *members, *data;
    sqlite3_str_appendall(t, "\"patterns\":[");
    for (size_t i = 0; i < n; i++) {
        sqlite3_str_appendall(t, i ? "," : "");
        cl_quote_to(t, patterns[i]);
    }
    sqlite3_str_appendall(t, "]");
    members = sqlite3_str_finish(t);
    data = cl_ask("set_scoped_models", members ? members : "", NULL, 0);
    sqlite3_free(members);
    free(data);
    return data ? 0 : -1;
}

/* Keeps a bug report; its id, or -1. */
static long long cl_bug_add(const char *workspace, const char *conversation, const char *model, const char *description) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    const char *k[4] = {"workspace", "session", "model", "description"}, *v[4] = {workspace, conversation, model, description};
    char *members, *data, *id;
    long long r;
    for (int i = 0; i < 4; i++) {
        char *m = cl_member(k[i], v[i]);
        sqlite3_str_appendf(t, "%s%s", i ? "," : "", m ? m : "");
        free(m);
    }
    members = sqlite3_str_finish(t);
    data = cl_ask("report_bug", members ? members : "", NULL, 0);
    sqlite3_free(members);
    id = data ? cl_get(data, "$.id") : NULL;
    r = id ? strtoll(id, NULL, 10) : -1;
    free(id);
    free(data);
    return r;
}

/* How many phones are paired for remote control. */
static int cl_remote_phones(void) {
    char *v = cl_field("get_remote_phones", NULL, NULL, "$.count");
    int n = v ? atoi(v) : 0;
    free(v);
    return n;
}

/* Whether hooks are configured for the workspace. */
static int cl_hooks_configured(void) {
    char *v = cl_field("get_hooks", NULL, NULL, "$.configured");
    int on = v && strcmp(v, "1") == 0;
    free(v);
    return on;
}

/* A process this interface started, recorded for pic ps under its
 * conversation: its id for cl_proc_end, or -1. */
static long long cl_proc_start(const char *kind, const char *command, long pid) {
    char members[512], *k = cl_member("kind", kind), *c = cl_member("command", command), *data, *id;
    long long r;
    (void)snprintf(members, sizeof members, "%s,%s,\"pid\":%ld,\"pgid\":%ld", k ? k : "\"kind\":\"\"",
                   c ? c : "\"command\":\"\"", pid, pid);
    free(k);
    free(c);
    data = cl_ask("proc_start", members, NULL, 0);
    id = data ? cl_get(data, "$.id") : NULL;
    r = id ? strtoll(id, NULL, 10) : -1;
    free(id);
    free(data);
    return r;
}

static void cl_proc_end(long long id, int exit_code, int sig) {
    char members[96], *data;
    (void)snprintf(members, sizeof members, "\"id\":%lld,\"exitCode\":%d,\"signal\":%d", id, exit_code, sig);
    data = cl_ask("proc_end", members, NULL, 0);
    free(data);
}

/* Pi's branchSummary.skipPrompt. */
static int cl_branch_skip_prompt(void) {
    char *v = cl_field("get_compaction_settings", NULL, NULL, "$.branchSummary.skipPrompt");
    int on = v && strcmp(v, "1") == 0;
    free(v);
    return on;
}

/* The manual's topic NAME as its file holds it (malloc'd), or NULL when there is no such topic. */
static char *cl_help_text(const char *name) { return cl_field("get_help", "topic", name, "$.text"); }

/* The manual's topic names joined by SEP (malloc'd), or NULL. */
static char *cl_help_topics(const char *sep) {
    char *data = cl_ask("get_help", "", NULL, 0), *v = data ? cl_sql("SELECT group_concat(value, ?2) FROM json_each(?1, '$.topics')", data, sep) : NULL;
    free(data);
    return v;
}

/* ---- committing output ------------------------------------------------ */

static void commit_lines(app *a, tui_lines *l) {
    (void)tui_transcript_lines(a->tr, (const char *const *)l->lines, l->n);
    if (!a->pt.on && !a->quiet_commit) {
        (void)tui_render_commit(a->r, (const char *const *)l->lines, l->n);
    }
    if (l->n) {
        a->last_blank = !*l->lines[l->n - 1];
    }
    tui_lines_clear(l);
}

/* Commits a tool call, a "!" command or thinking as an item Ctrl+O and Ctrl+T
 * draw again: its lines as they look now go to the screen. */
static void commit_drawn(app *a, tui_lines *l) {
    if (!a->pt.on && !a->quiet_commit) {
        (void)tui_render_commit(a->r, (const char *const *)l->lines, l->n);
    }
    if (l->n) {
        a->last_blank = !*l->lines[l->n - 1];
    }
    tui_lines_clear(l);
}

static size_t transcript_cols(const app *a) {
    if (a->r) {
        return tui_render_content_cols(a->r);
    }
    return a->cols > 0 ? (size_t)a->cols : 1;
}

static void commit_tool(app *a, const tui_tool *t) {
    tui_lines l = {NULL, 0, 0};
    if (!a->last_blank) { /* Pi's spacer above a tool block */
        (void)tui_lines_add(&l, "", 0);
        commit_lines(a, &l);
    }
    (void)tui_transcript_tool(a->tr, t);
    (void)tui_tool_lines(t, a->expand_tools, transcript_cols(a), &l);
    commit_drawn(a, &l);
}

static void commit_bash(app *a, const tui_bash *b) {
    tui_lines l = {NULL, 0, 0};
    (void)tui_transcript_bash(a->tr, b);
    (void)tui_bash_lines(b, a->expand_tools, transcript_cols(a), &l);
    commit_drawn(a, &l);
}

/* Everything committed, drawn again with the toggles as they are now (Pi
 * re-renders every block on Ctrl+O and Ctrl+T). */
static void redraw_transcript(app *a) {
    tui_lines l = {NULL, 0, 0};
    tui_transcript *tr = a->pt.on && a->pt.tr ? a->pt.tr : a->tr;
    if (tui_transcript_render(tr, a->expand_tools, a->hide_thinking, transcript_cols(a), &l) == 0) {
        (void)tui_render_replace(a->r, (const char *const *)l.lines, l.n);
    }
    tui_lines_clear(&l);
}

/* Commits text wrapped to the width, each line prefixed with PREFIX (a
 * style, or ""). */
static void commit_text(app *a, const char *prefix, const char *s) {
    tui_lines l = {NULL, 0, 0}, out = {NULL, 0, 0};
    size_t cols = transcript_cols(a);
    if (tui_wrap(s, strlen(s), cols, &l) != 0) {
        return;
    }
    for (size_t i = 0; i < l.n; i++) {
        app_text t = {NULL, 0, 0};
        (void)text_add(&t, prefix, strlen(prefix));
        (void)text_add(&t, l.lines[i], strlen(l.lines[i]));
        if (*prefix) {
            (void)text_add(&t, RESET, strlen(RESET));
        }
        (void)tui_lines_add(&out, t.buf ? t.buf : "", t.len);
        free(t.buf);
    }
    tui_lines_clear(&l);
    commit_lines(a, &out);
}

static void notice(app *a, const char *style, const char *fmt, ...) {
    char small[1024], *msg = small;
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof small && (msg = malloc((size_t)n + 1)) != NULL) { /* /hotkeys, /help: several kilobytes */
        va_start(ap, fmt);
        (void)vsnprintf(msg, (size_t)n + 1, fmt, ap);
        va_end(ap);
    }
    commit_text(a, style, msg ? msg : small);
    if (msg != small) {
        free(msg);
    }
}

/* A message the user sent, on Pi's user-message background. */
static void commit_user(app *a, const char *msg) {
    tui_lines l = {NULL, 0, 0};
    (void)tui_lines_add(&l, "", 0);
    (void)tui_user_message_lines(msg, transcript_cols(a), a->links, &l);
    (void)tui_lines_add(&l, "", 0);
    commit_lines(a, &l);
}

/* Viewport-aware height cap for inline image previews. */
static int app_image_max_rows(const app *a) {
    int vp, avail;
    if (a->r && tui_render_is_fullscreen(a->r)) {
        vp = a->rows > 6 ? a->rows - 6 : 1;
    } else {
        if (a->rows <= 0) {
            return 0; /* default cap (16) */
        }
        vp = a->rows;
    }
    avail = (vp * 3) / 5;
    if (avail > 16) {
        avail = 16;
    }
    return avail > 0 ? avail : 1;
}

static void sync_image_opts(app *a) {
    tui_transcript_image_opts(a->tr, a->img_proto, a->cell_w, a->cell_h, app_image_max_rows(a), a->show_images);
    if (a->pt.tr) {
        tui_transcript_image_opts(a->pt.tr, a->img_proto, a->cell_w, a->cell_h, app_image_max_rows(a), a->show_images);
    }
}

/* Commits a scaled image preview (or muted fallback) to the transcript and screen. */
static void commit_image(app *a, const unsigned char *data, size_t len, const char *mime, const char *filename) {
    tui_lines l = {NULL, 0, 0};
    if (!data || !len) {
        return;
    }
    (void)tui_transcript_image(a->tr, data, len, mime, filename);
    if (tui_image_render(data, len, mime, filename, (int)transcript_cols(a), app_image_max_rows(a), a->cell_w,
                         a->cell_h, a->img_proto, a->show_images, &l) == 0 &&
        l.n > 0) {
        commit_drawn(a, &l);
    }
    tui_lines_clear(&l);
}

/* Decodes a base64 image string into a freshly malloc'd buffer; NULL on error. */
static unsigned char *decode_b64_image(const char *b64, size_t *out_len) {
    size_t n, cap, got;
    unsigned char *raw;
    if (!b64 || !*b64) {
        return NULL;
    }
    n = strlen(b64);
    cap = 3 * (n / 4) + 4;
    raw = malloc(cap);
    if (!raw) {
        return NULL;
    }
    got = pic_base64_decode(b64, n, raw);
    if (got == (size_t)-1 || got == 0) {
        free(raw);
        return NULL;
    }
    *out_len = got;
    return raw;
}

/* Commits every {"type":"image","data":BASE64,"mimeType":TYPE} element of JSON array ARR_PATH,
 * skipping the first SKIP image blocks (use (size_t)-1 to skip all). */
static void commit_json_images(app *a, const char *doc, const char *arr_path, const char *filename, size_t skip) {
    size_t seen = 0;
    if (skip == (size_t)-1) {
        return;
    }
    for (int i = 0; i < 64; i++) {
        char path[96], *bt, *b64, *mime;
        (void)snprintf(path, sizeof path, "%s[%d].type", arr_path, i);
        bt = jget(a, doc, path);
        if (!bt) {
            break;
        }
        if (strcmp(bt, "image") == 0) {
            if (seen++ >= skip) {
                (void)snprintf(path, sizeof path, "%s[%d].data", arr_path, i);
                b64 = jget(a, doc, path);
                (void)snprintf(path, sizeof path, "%s[%d].mimeType", arr_path, i);
                mime = jget(a, doc, path);
                if (b64) {
                    size_t raw_len = 0;
                    unsigned char *raw = decode_b64_image(b64, &raw_len);
                    if (raw) {
                        commit_image(a, raw, raw_len, mime ? mime : pic_image_sniff(raw, raw_len), filename);
                        free(raw);
                    }
                }
                free(b64);
                free(mime);
            }
        }
        free(bt);
    }
}

/* Extracts {"type":"image"} blocks from JSON array ARR_PATH onto tool block B. */
static void tool_extract_images(app *a, toolblk *b, const char *doc, const char *arr_path) {
    const char *fname = strcmp(b->name, "read") == 0 && b->title && b->title[0] ? b->title : NULL;
    for (int i = 0; i < 64; i++) {
        char path[96], *bt, *b64, *mime;
        (void)snprintf(path, sizeof path, "%s[%d].type", arr_path, i);
        bt = jget(a, doc, path);
        if (!bt) {
            break;
        }
        if (strcmp(bt, "image") == 0) {
            (void)snprintf(path, sizeof path, "%s[%d].data", arr_path, i);
            b64 = jget(a, doc, path);
            (void)snprintf(path, sizeof path, "%s[%d].mimeType", arr_path, i);
            mime = jget(a, doc, path);
            if (b64) {
                size_t raw_len = 0;
                unsigned char *raw = decode_b64_image(b64, &raw_len);
                if (raw) {
                    tool_img *grown = realloc(b->imgs, (size_t)(b->nimgs + 1) * sizeof *grown);
                    if (grown) {
                        const char *m = mime ? mime : pic_image_sniff(raw, raw_len);
                        b->imgs = grown;
                        b->imgs[b->nimgs].data = raw;
                        b->imgs[b->nimgs].len = raw_len;
                        b->imgs[b->nimgs].mime = m ? strdup(m) : NULL;
                        b->imgs[b->nimgs].filename = fname ? strdup(fname) : NULL;
                        b->nimgs++;
                    } else {
                        free(raw);
                    }
                }
            }
            free(b64);
            free(mime);
        }
        free(bt);
    }
}

static void md_opts(const app *a, tui_md_opts *o) {
    o->base = NULL;
    o->links = a->links;
    o->preserve = 0;
}

/* The uncommitted part of the streamed reply as styled, wrapped lines. */
static void stream_lines(app *a, tui_lines *out) {
    tui_md_opts o;
    const char *s = a->stream.buf ? a->stream.buf + a->stream_off : "";
    md_opts(a, &o);
    (void)tui_markdown(s, strlen(s), transcript_cols(a), &o, out);
}

/* Commits the first finished block of the reply: up to its blank line. A block
 * too long to wait for (no blank line yet) goes a line at a time. 0 when there
 * is nothing finished. */
static int commit_head_line(app *a) {
    const char *s = a->stream.buf ? a->stream.buf + a->stream_off : "", *nl;
    size_t cols = transcript_cols(a), n = tui_markdown_block_len(s);
    tui_md_opts o;
    tui_lines l = {NULL, 0, 0};
    md_opts(a, &o);
    if (n) {
        (void)tui_markdown(s, n, cols, &o, &l);
        (void)tui_lines_add(&l, "", 0); /* the blank line between blocks */
        commit_lines(a, &l);
        a->stream_off += n;
        return 1;
    }
    if (!(nl = strchr(s, '\n')) || (!a->stream_fence && tui_markdown_table_open(s))) {
        return 0;
    }
    (void)tui_markdown_line(s, (size_t)(nl - s), &a->stream_fence, cols, &o, &l);
    commit_lines(a, &l);
    a->stream_off += (size_t)(nl - s) + 1;
    return 1;
}

/* Whether thinking is hidden, read from the saved setting (the settings
 * menu, Ctrl+T and other pics may change it at any time). */
static int thinking_hidden(app *a) {
    char *hide = cl_setting("hideThinking");
    a->hide_thinking = hide && strcmp(hide, "true") == 0;
    free(hide);
    return a->hide_thinking;
}

/* Commits the reply's thinking: Pi's thinking block, or its one-line marker
 * when hidden, after a blank line. */
static void commit_thinking(app *a) {
    if (a->thinking.len && a->thinking.buf[strspn(a->thinking.buf, " \t\r\n")]) {
        tui_lines l = {NULL, 0, 0};
        (void)tui_lines_add(&l, "", 0);
        commit_lines(a, &l);
        (void)tui_transcript_thinking(a->tr, a->thinking.buf);
        (void)tui_thinking_lines(a->thinking.buf, thinking_hidden(a), transcript_cols(a), &l);
        commit_drawn(a, &l);
        (void)tui_lines_add(&l, "", 0); /* Pi's spacer after a thinking run */
        commit_lines(a, &l);
    }
    text_clear(&a->thinking);
}

/* Commits what is left of the streamed reply and starts the next one. */
static void commit_stream(app *a) {
    tui_lines l = {NULL, 0, 0};
    commit_thinking(a);
    if (a->stream.len) { /* kept for /copy */
        free(a->last_reply);
        a->last_reply = strdup(a->stream.buf);
    }
    stream_lines(a, &l);
    if (l.n) {
        commit_lines(a, &l);
    }
    tui_lines_clear(&l);
    text_clear(&a->stream);
    text_clear(&a->thinking);
    a->stream_off = 0;
    a->stream_fence = 0;
}

/* ---- the live area ---------------------------------------------------- */

static void fmt_tokens(long long n, char *out, size_t cap) {
    if (n >= 1000000) {
        (void)snprintf(out, cap, "%.1fM", (double)n / 1e6);
    } else if (n >= 1000) {
        (void)snprintf(out, cap, "%.1fk", (double)n / 1e3);
    } else {
        (void)snprintf(out, cap, "%lld", n);
    }
}

static void add_fit(tui_lines *l, const char *style, const char *s, int cols) {
    app_text t = {NULL, 0, 0};
    size_t fit = tui_fit(s, strlen(s), cols > 0 ? (size_t)cols : 1);
    (void)text_add(&t, style, strlen(style));
    (void)text_add(&t, s, fit);
    (void)text_add(&t, RESET, strlen(RESET));
    (void)tui_lines_add(l, t.buf, t.len);
    free(t.buf);
}

/* ---- the thinking level ------------------------------------------------- */

/* Pi's clampThinkingLevel over the model's supported levels: WANT if
 * supported, else the nearest supported level above it, else below. */
static const char *clamp_level(const app *a, const char *want) {
    int w = pic_thinking_index(want);
    if (a->nlvl == 0) {
        return "";
    }
    for (int d = 0; w >= 0 && d < PIC_THINKING_LEVELS; d++) {
        for (int i = 0; i < a->nlvl; i++) {
            if (pic_thinking_index(a->lvls[i]) == w + d) {
                return a->lvls[i];
            }
        }
    }
    for (int d = 1; w >= 0 && d < PIC_THINKING_LEVELS; d++) {
        for (int i = 0; i < a->nlvl; i++) {
            if (pic_thinking_index(a->lvls[i]) == w - d) {
                return a->lvls[i];
            }
        }
    }
    return a->lvls[a->nlvl - 1];
}

/* The level a request will use, as pic ask works it out (the session's,
 * else the model's saved one, else the default, else medium), clamped to what
 * the model supports; the levels themselves are cached per model. */
static void refresh_level(app *a) {
    pic_model m;
    char err[PIC_ERR_CAP], key[320], *saved = NULL;
    (void)snprintf(a->lvl_for, sizeof a->lvl_for, "%s", a->model);
    if (pic_model_resolve(a->model, &m, err, sizeof err) == 0) {
        a->nlvl = pic_model_thinking_levels(&m, a->lvls);
        a->window = a->o->context_window >= 0 ? a->o->context_window : m.context_window; /* the footer's percentage before the first request */
    } else {
        a->nlvl = 0;
    }
    a->level[0] = '\0';
    if (a->nlvl == 0) {
        return;
    }
    if (a->think_level[0]) {
        (void)snprintf(a->level, sizeof a->level, "%s", clamp_level(a, a->think_level));
        return;
    }
    (void)snprintf(key, sizeof key, "thinkingLevel:%s", a->model);
    saved = cl_setting(key);
    if (pic_thinking_index(saved) < 0) {
        free(saved);
        saved = cl_setting("defaultThinkingLevel");
    }
    (void)snprintf(a->level, sizeof a->level, "%s", clamp_level(a, pic_thinking_index(saved) >= 0 ? saved : "medium"));
    free(saved);
}

static void ensure_level(app *a) {
    if (strcmp(a->lvl_for, a->model) != 0 || !a->lvl_for[0]) {
        refresh_level(a);
    }
}

static void set_level(app *a, const char *level) {
    (void)snprintf(a->think_level, sizeof a->think_level, "%s", level);
    refresh_level(a);
    notice(a, DIM, "thinking level: %s", a->level);
}

/* Shift+Tab: the next level the model supports, wrapping (Pi's cycleThinkingLevel). */
static void cycle_level(app *a) {
    int at = 0;
    ensure_level(a);
    if (a->nlvl <= 1) {
        notice(a, DIM, "%s does not support thinking levels", a->model);
        return;
    }
    for (int i = 0; i < a->nlvl; i++) {
        at = strcmp(a->lvls[i], a->level) == 0 ? i : at;
    }
    set_level(a, a->lvls[(at + 1) % a->nlvl]);
}

static void picker_draw(app *a, int form, size_t width, size_t list, tui_lines *out, int *crow, int *ccol);
static size_t picker_box_list(app *a, size_t w, size_t h);
static void picker_key(app *a, const tui_key *k);
static void stg_open(app *a, const char *id);
static void stg_lines(app *a, tui_lines *tail, int *crow, int *ccol);
static void overlay_lines(app *a, tui_lines *tail);
static void login_lines(app *a, tui_lines *tail);
static void overlay_key(app *a, const tui_key *k);
static void on_key(app *a, tui_key *k);
static void ov_free(app *a);
static void submit(app *a, char *msg);
static void restore_texts(app *a, char *const *texts, int n);
static const tui_command *template_for(const app *a, const char *line);
static int skill_for(const app *a, const char *line);
static void pump_refresh(app *a);
static void pump_keychk(app *a);
static void app_models_free(app *a);
static void menu_lines(app *a, tui_lines *tail);
static void block_lines(const toolblk *b, int expanded, size_t cols, tui_lines *out);

/* Pi colours the editor's border by thinking level, and as bash mode while the line starts with "!". */
static const char *editor_border(app *a) {
    const char *cur = tui_editor_text(a->ed);
    if (cur[strspn(cur, " \t")] == '!') {
        return tui_fg(TUI_T_BASH_MODE);
    }
    ensure_level(a);
    return tui_fg(tui_thinking_token(a->nlvl > 1 ? a->level : "off"));
}

#ifdef __APPLE__
#define LINK_CLICK "Cmd-click"
#else
#define LINK_CLICK "Ctrl-click"
#endif
static int mouse_apply(app *a);
static void mouse_set(app *a, int on);
static void mouse_take_back(app *a);

/* The status row while a right click has handed the mouse to the terminal. */
#define MOUSE_RELEASED "mouse released: terminal menu, selection and " LINK_CLICK " work until a key"
/* Over ssh a link click releases the mouse so the next click is the local terminal's, which opens the link on the
 * user's computer (whose platform pic cannot see from here). */
#define MOUSE_RELEASED_LINK "Cmd- or Ctrl-click the link again to open it on this computer (copied)"

static void ep_lines(app *a, tui_lines *tail);

/* How often the open panel asks whether a setting changed (pic settings, a phone, another pic). */
#define STG_POLL_MS 500

/* The rows docked above the footer, or the panel's one line under STG_LINE_COLS x STG_LINE_ROWS. */
#define STG_LINE_COLS 40
#define STG_LINE_ROWS 8
#define STG_DOCK_LIST 10
/* It floats in fullscreen with this much room for the transcript, at most STG_BOX_COLS wide, a margin
 * of STG_BOX_MARGIN on each side, and a row above and below. */
#define STG_FLOAT_COLS 64
#define STG_FLOAT_ROWS 14
#define STG_BOX_COLS 72
#define STG_BOX_MARGIN 4

/* The model picker's box is at most this wide: its columns need more room than the settings. */
#define MP_BOX_COLS 100

/* The panel on screen: the settings panel over /auth over /mcp over /agents, or NULL when none is open. */
static tui_panel *stg_panel(app *a, tui_settings **l) {
    *l = a->sp.on ? &a->sp.l : a->au.on ? &a->au.l : a->mc.on ? &a->mc.l : &a->ag.l;
    return a->sp.on ? &a->sp.p : a->au.on ? &a->au.p : a->mc.on ? &a->mc.p : a->ag.on ? &a->ag.p : NULL;
}

/* The layer over everything, the settings panel or /auth (stg_panel) or else the model picker, as a box
 * over the transcript when it is open, the screen is fullscreen and the transcript has room for one above
 * a dock of DOCK rows: 1. Otherwise there is no box: 0. */
static int stg_float(app *a, int dock) {
    int area = a->rows - dock;
    tui_settings *pl;
    tui_panel *pp = stg_panel(a, &pl);
    if ((pp || a->mp_open) && tui_render_is_fullscreen(a->r) && a->cols >= STG_FLOAT_COLS && area >= STG_FLOAT_ROWS) {
        size_t w = (size_t)a->cols - 2 * STG_BOX_MARGIN, h = (size_t)area - 2;
        tui_lines box = {NULL, 0, 0};
        int r = -1, c = 0;
        if (pp) {
            size_t len = tui_panel_list_len(pp, pl);
            size_t max_w = a->ag.on ? 92 : STG_BOX_COLS;
            if (w > max_w) {
                w = max_w;
            }
            if (h > len + TUI_PANEL_CHROME) {
                h = len + TUI_PANEL_CHROME;
            }
            (void)tui_panel_lines(pp, pl, TUI_PANEL_BOX, w, h - TUI_PANEL_CHROME, &box, &r, &c);
        } else {
            if (w > MP_BOX_COLS) {
                w = MP_BOX_COLS;
            }
            picker_draw(a, TUI_PANEL_BOX, w, picker_box_list(a, w, h), &box, &r, &c);
        }
        (void)tui_render_box(a->r, (const char *const *)box.lines, box.n, w, r, c);
        tui_lines_clear(&box);
        return 1;
    }
    (void)tui_render_box(a->r, NULL, 0, 0, -1, 0);
    return 0;
}

/* The panel docked above the footer (regular mode, a small window), or its one line in a tiny one; the
 * cursor at line *crow (of tail), column *ccol. */
static void stg_lines(app *a, tui_lines *tail, int *crow, int *ccol) {
    size_t base = tail->n;
    int list = a->rows - 2 - (TUI_PANEL_CHROME - 1) - 1; /* the footer, the panel's own rows, a row to spare */
    int r = -1, c = 0;
    tui_settings *pl;
    tui_panel *pp = stg_panel(a, &pl);
    if (!pp) {
        return;
    }
    if (list > STG_DOCK_LIST) {
        list = STG_DOCK_LIST;
    }
    if (a->cols < STG_LINE_COLS || a->rows < STG_LINE_ROWS || list < 2) {
        (void)tui_panel_lines(pp, pl, TUI_PANEL_LINE, a->cols > 0 ? (size_t)a->cols : 1, 0, tail, &r, &c);
    } else {
        (void)tui_panel_lines(pp, pl, TUI_PANEL_DOCK, (size_t)a->cols, (size_t)list, tail, &r, &c);
    }
    *crow = r >= (int)base ? r : -1;
    *ccol = c;
}

/* The model picker docked above the footer, or its one line, as the settings panel's. */
static void picker_dock(app *a, tui_lines *tail, int *crow, int *ccol) {
    size_t base = tail->n, cols = a->cols > 0 ? (size_t)a->cols : 1, list;
    int r = -1, c = 0, room = a->rows - 2 - 1; /* the footer and a row to spare */
    /* the dock's own rows are the box's but its two borders, the box as wide as these columns' */
    list = room > 0 ? picker_box_list(a, cols + 3, (size_t)room + 2) : 1;
    if (list > STG_DOCK_LIST) {
        list = STG_DOCK_LIST;
    }
    if (a->cols < STG_LINE_COLS || a->rows < STG_LINE_ROWS || list < 2) {
        picker_draw(a, TUI_PANEL_LINE, cols, 0, tail, &r, &c);
    } else {
        picker_draw(a, TUI_PANEL_DOCK, cols, list, tail, &r, &c);
    }
    *crow = r >= (int)base ? r : -1;
    *ccol = c;
}

static void draw(app *a) {
    static const char *const frames[] = {"\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9", "\xe2\xa0\xb8", "\xe2\xa0\xbc",
                                         "\xe2\xa0\xb4", "\xe2\xa0\xa6", "\xe2\xa0\xa7", "\xe2\xa0\x87", "\xe2\xa0\x8f"};
    tui_lines live = {NULL, 0, 0}, tail = {NULL, 0, 0};
    int crow = -1, ccol = 0, budget;
    char line[1024], mdl[1024];
    const char *home = getenv("HOME");
    const char *ws = a->o->workspace;
    /* Below the reply: status, queue, editor and its menu (or a picker), footer. */
    if (a->lg) {
        login_lines(a, &tail);
    } else if (a->ep) {
        ep_lines(a, &tail);
    } else if (a->ov) {
        overlay_lines(a, &tail);
    } else if (a->picking) {
        add_fit(&tail, BOLD,
                a->pick_trash      ? "Deleted conversations (up/down, enter: restore, esc):"
                : a->pick_archived ? "Archived conversations (up/down, enter: resume, a: unarchive, esc):"
                                   : a->pick_all ? "Every folder's conversations (up/down, enter, / search, tab: this folder, esc):"
                                   : "Resume a conversation (up/down, enter, d: delete, a: archive, space: mark, / search, tab: all folders, esc):",
                a->cols);
        if (a->pick_filtering || a->pick_filter[0]) {
            (void)snprintf(line, sizeof line, "search: %s%s", a->pick_filter, a->pick_filtering ? "_" : "");
            add_fit(&tail, YELLOW, line, a->cols);
        }
        if (a->npick == 0 && a->pick_filter[0]) {
            add_fit(&tail, DIM, "  nothing matches", a->cols);
        }
        if (a->pick_msg[0]) {
            add_fit(&tail, YELLOW, a->pick_msg, a->cols);
        }
        for (int i = 0; i < a->npick && i < 12; i++) {
            int at = a->pick_at < 12 ? i : a->pick_at - 11 + i;
            if (at >= a->npick) {
                break;
            }
            (void)snprintf(line, sizeof line, "%s%s %s", at == a->pick_at ? ">" : " ",
                           a->pick_mark && a->pick_mark[at] ? "*" : " ", a->pick_rows[at]);
            add_fit(&tail, at == a->pick_at ? CYAN : "", line, a->cols);
        }
        if (a->npick > 12) { /* Pi's "(selected/total)" under a long list */
            (void)snprintf(line, sizeof line, "  (%d/%d)", a->pick_at + 1, a->npick);
            add_fit(&tail, DIM, line, a->cols);
        }
    } else if (a->pt.on) {
        portal_draw_dock(a, &tail, &crow, &ccol, frames[a->spin % 10]);
        goto after_footer;
    } else {
        const char *bsgr = DIM, *bst = "";
        char bbuf[1024];
        if (a->flash[0] && now_ms() < a->flash_until) {
            bst = a->flash;
        } else if (a->mouse_released) {
            bst = a->released_why ? a->released_why : MOUSE_RELEASED;
        } else if (a->working) {
            char retry[160];
            if (a->retry_n > 0) {
                tui_retry_status(a->retry_n, a->retry_max, a->retry_delay, now_ms() - a->retry_at, retry, sizeof retry);
            }
            (void)snprintf(bbuf, sizeof bbuf, "%s %s", frames[a->spin % 10],
                           a->interrupted ? "Stopping\xe2\x80\xa6" : a->retry_n > 0 ? retry : a->status[0] ? a->status : "Working\xe2\x80\xa6 (esc to interrupt)");
            bst = bbuf;
            bsgr = a->retry_n > 0 || a->status[0] ? YELLOW : DIM;
        } else if (a->ext_running) { /* a request another pic runs: what typing and Esc do to it. Still, not
                                       * a spinner: this one redraws nothing while that request is quiet */
            bst = "\xe2\x97\x8f Running in another pic\xe2\x80\xa6 (type to steer, esc to stop)";
        } else if (a->status[0]) {
            bst = a->status;
            bsgr = YELLOW;
        }
        if (a->ag.hud_n > 0) {
            ag_hud_lines(a, &tail, frames[a->spin % 10]);
        }
        if (a->nsteer + a->nfollow + a->nqueue > 0) { /* Pi's pending-messages rows */
            (void)tui_lines_add(&tail, "", 0);
            for (int i = 0; i < a->nsteer; i++) {
                (void)snprintf(line, sizeof line, " Steering: %s", a->steer_q[i]);
                add_fit(&tail, DIM, line, a->cols);
            }
            for (int i = 0; i < a->nfollow; i++) {
                (void)snprintf(line, sizeof line, " Follow-up: %s", a->follow_q[i]);
                add_fit(&tail, DIM, line, a->cols);
            }
            for (int i = 0; i < a->nqueue; i++) {
                (void)snprintf(line, sizeof line, " Follow-up: %s", a->queue[i]);
                add_fit(&tail, DIM, line, a->cols);
            }
            add_fit(&tail, DIM, " \xe2\x86\xb3 up to edit queued messages", a->cols);
        }
        {
            size_t before, cols = a->cols > 2 ? (size_t)a->cols : 2;
            int er = 0, ec = 0;
            const char *bc = editor_border(a);
            /* Pi's editor: status in the top border; Claude Code's: the session's name at its right */
            (void)tui_border_line_titled(bc, bsgr, bst, a->name[0] ? a->name : a->conv_title, cols, &tail);
            before = tail.n;
            if (a->hs.on) { /* readline's prompt: the entry found, the query at the cursor */
                const char *pre = a->hs.fail ? "(failed reverse-i-search)`" : "(reverse-i-search)`";
                const char *m = a->hs.at >= 0 ? tui_editor_history_at(a->ed, (size_t)a->hs.at) : "";
                char row[1024];
                (void)snprintf(row, sizeof row, "%s%s': %.*s", pre, a->hs.q, (int)strcspn(m, "\n"), m);
                add_fit(&tail, "", row, (int)cols);
                crow = (int)before;
                ccol = (int)tui_width(pre, strlen(pre)) + (int)tui_width(a->hs.q, strlen(a->hs.q));
                if (ccol >= (int)cols) {
                    ccol = (int)cols - 1;
                }
            } else if (tui_editor_render(a->ed, cols, &tail, &er, &ec) == 0) {
                crow = (int)before + er;
                ccol = ec;
            }
            (void)tui_border_line_in(bc, NULL, "", cols, &tail);
        }
        menu_lines(a, &tail);
    }
    /* footer: where (cwd, branch, conversation), and "remote on" while pic remote is connected
     * (Claude Code's "/rc active"; left out when narrow); then tokens, context, model */
    {
        char watching[96];
        const char *mark = NULL;
        int rc_up = a->rc_on && strcmp(a->rc_state, "connected") == 0;
        int rc_show = (a->rc_on || a->rc_devices > 0) && a->cols >= 40; /* Claude Code's "/rc": green connected, dim otherwise */
        if (rc_up && a->rc_watch) { /* a phone has this conversation open */
            if (a->rc_watch == 1) {
                (void)snprintf(watching, sizeof watching, "%.40s watching", a->rc_watch_name);
            } else {
                (void)snprintf(watching, sizeof watching, "%d phones watching", a->rc_watch);
            }
            mark = watching;
        }
        char wakes[160], ags[80], both[320], all[380];
        const char *perm = perm_shown(a);
        wk_mark(a, wakes, sizeof wakes);
        ag_mark(a, ags, sizeof ags);
        if (ags[0]) { /* active subagents, before remote control's mark */
            (void)snprintf(both, sizeof both, "%s%s%s", ags, mark ? " \xc2\xb7 " : "", mark ? mark : "");
            mark = both;
        }
        if (wakes[0]) { /* the loops, before subagents and remote control */
            char tmp[320];
            (void)snprintf(tmp, sizeof tmp, "%s%s%s", wakes, mark ? " \xc2\xb7 " : "", mark ? mark : "");
            (void)snprintf(both, sizeof both, "%s", tmp);
            mark = both;
        }
        if (perm) { /* the permission mode, when it asks or refuses, first */
            (void)snprintf(all, sizeof all, "%s%s%s", perm, mark ? " \xc2\xb7 " : "", mark ? mark : "");
            mark = all;
        }
        int room = mark && a->cols >= 60 ? (int)strlen(mark) + 3 : 0;
        int rcw = rc_show ? 5 : 0;
        tui_footer_where(ws, home, a->branch, a->name[0] ? a->name : a->conv_title[0] ? a->conv_title : a->conversation[0] ? a->conversation : "new conversation",
                         a->cols - room - rcw > 0 ? (size_t)(a->cols - room - rcw) : 1, line, sizeof line);
        if (room) {
            size_t n = strlen(line);
            (void)snprintf(line + n, sizeof line - n, " \xc2\xb7 %s", mark);
        }
        a->rc_x = -1;
        if (rc_show) { /* "/rc" at the right edge of this row */
            app_text t = {NULL, 0, 0};
            size_t fit = tui_fit(line, strlen(line), (size_t)a->cols - 5), w = tui_width(line, fit);
            (void)text_add(&t, DIM, strlen(DIM));
            (void)text_add(&t, line, fit);
            for (size_t i = w; i + 3 < (size_t)a->cols; i++) {
                (void)text_add(&t, " ", 1);
            }
            (void)text_add(&t, RESET, strlen(RESET));
            (void)text_add(&t, rc_up ? GREEN : DIM, strlen(rc_up ? GREEN : DIM));
            (void)text_add(&t, "/rc", 3);
            (void)text_add(&t, RESET, strlen(RESET));
            a->rc_x = a->cols - 3;
            if (a->up_ready) {
                add_fit(&tail, GREEN, a->up_want ? "\xe2\x9c\x94 Update installed \xc2\xb7 restarting after this reply" : "\xe2\x9c\x94 Update installed \xc2\xb7 /restart to update", a->cols);
            }
            (void)tui_lines_add(&tail, t.buf, t.len);
            free(t.buf);
            goto footer_done;
        }
    }
    if (a->up_ready) { /* Claude Code's "Update installed", above where this is */
        add_fit(&tail, GREEN, a->up_want ? "\xe2\x9c\x94 Update installed \xc2\xb7 restarting after this reply" : "\xe2\x9c\x94 Update installed \xc2\xb7 /restart to update", a->cols);
    }
    add_fit(&tail, DIM, line, a->cols);
footer_done:
    ensure_level(a);
    {
        tui_footer f = {a->in, a->out, a->cache_read, a->cache_write, a->context, a->window, a->model,
                        a->nlvl > 1 ? a->level : "", a->expand_tools, a->cost, NULL, NULL, a->ft_hit};
        key_footer(a);
        f.key = a->key_seg;
        f.alert = a->key_alert;
        tui_footer_stats(&f, a->cols > 0 ? (size_t)a->cols : 1, mdl, sizeof mdl);
        (void)tui_lines_add(&tail, mdl, strlen(mdl));
    }
after_footer:
    /* The settings panel: a box over the transcript where there is room, everything above it as it
     * was; otherwise it takes the place of what is above the footer. */
    if (!stg_float(a, (int)tail.n) && (a->sp.on || a->au.on || a->mc.on || a->ag.on || a->mp_open)) {
        tui_lines dock = tail;
        tail = (tui_lines){NULL, 0, 0};
        crow = -1;
        if (a->sp.on || a->au.on || a->mc.on || a->ag.on) {
            stg_lines(a, &tail, &crow, &ccol);
        } else {
            picker_dock(a, &tail, &crow, &ccol);
        }
        for (size_t i = dock.n >= 2 ? dock.n - 2 : 0; i < dock.n; i++) {
            (void)tui_lines_add(&tail, dock.lines[i], strlen(dock.lines[i]));
        }
        tui_lines_clear(&dock);
    }
    /* Above: the reply being written. When it no longer fits, its finished
     * lines (ending in a newline) go to the scrollback for good. */
    budget = a->rows - 1 - (int)tail.n - 1;
    if (budget < 2) {
        budget = 2;
    }
    if (a->pt.on) {
        portal_draw_live(a, &live, budget, frames[a->spin % 10]);
    } else if (a->stream.len || a->thinking.len || a->nblocks) {
        tui_lines s = {NULL, 0, 0};
        if (a->stream.len) {
            stream_lines(a, &s);
            while ((int)s.n > budget && commit_head_line(a)) {
                tui_lines_clear(&s);
                stream_lines(a, &s);
            }
        } else if (a->thinking.len) { /* Pi's thinking block as it grows: as much of its end as fits */
            tui_lines t = {NULL, 0, 0};
            (void)tui_lines_add(&s, "", 0);
            (void)tui_thinking_lines(a->thinking.buf, a->hide_thinking, transcript_cols(a), &t);
            for (size_t i = t.n > (size_t)budget ? t.n - (size_t)budget : 0; i < t.n; i++) {
                (void)tui_lines_add(&s, t.lines[i], strlen(t.lines[i]));
            }
            tui_lines_clear(&t);
        }
        for (size_t i = 0; i < s.n; i++) {
            (void)tui_lines_add(&live, s.lines[i], strlen(s.lines[i]));
        }
        tui_lines_clear(&s);
        for (int i = 0; i < a->nblocks; i++) {
            if (i > 0 || live.n > 0 || !a->last_blank) { /* Pi's spacer above a tool block */
                (void)tui_lines_add(&live, "", 0);
            }
            block_lines(&a->blocks[i], a->expand_tools, transcript_cols(a), &live);
        }
        (void)tui_lines_add(&live, "", 0);
    }
    if (a->bash.running) {
        tui_bash b = {a->bash.cmd, a->bash.live ? a->bash.live : "", TUI_BASH_RUNNING, 0, a->bash.no_context};
        (void)tui_bash_lines(&b, a->expand_tools, transcript_cols(a), &live);
    }
    size_t split = live.n; /* fullscreen: the transcript's live end, then the dock */
    if (crow >= 0) {
        crow += (int)live.n;
    }
    for (size_t i = 0; i < tail.n; i++) {
        (void)tui_lines_add(&live, tail.lines[i], strlen(tail.lines[i]));
    }
    (void)tui_render_draw_split(a->r, (const char *const *)live.lines, live.n, split, crow, ccol, a->rows);
    tui_lines_clear(&live);
    tui_lines_clear(&tail);
}

/* ---- child processes -------------------------------------------------- */

/* The token that makes this interface the owner of its children's
 * conversations for hooks (PIC_HOOK_OWNER): each child fires SessionStart
 * once per conversation, and the interface ends them (hook_end). */
static char hook_owner[64];

/* A file descriptor holding TEXT, at offset 0 and close-on-exec: an unlinked
 * temporary file (mode 0600), so a child reads it as /dev/fd/N and neither
 * argv, where ps shows it, nor the disk keeps it. -1 when it cannot be made. */
static int text_fd(const char *text) {
    FILE *f = tmpfile();
    size_t len = strlen(text);
    int fd = -1;
    if (!f) {
        return -1;
    }
    if (fwrite(text, 1, len, f) == len && fflush(f) == 0 && (fd = dup(fileno(f))) >= 0 &&
        (lseek(fd, 0, SEEK_SET) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)) {
        close(fd);
        fd = -1;
    }
    (void)fclose(f);
    return fd;
}

static void close_fds(const int *fds, size_t n) {
    for (size_t i = 0; i < n; i++) {
        close(fds[i]);
    }
}

#define SPAWN_CONFIGS 16 /* --mcp-config's, at most (main.c) */

/* argv for this pic with the journal, workspace and model, then ARGS. commands:
 * its stdin is a pipe (c->in) for Pi's RPC lines, else /dev/null. */
static int spawn_in(app *a, app_child *c, const char *const *args, int commands) {
    char exec_s[16], window_s[24], cfg_path[SPAWN_CONFIGS][32];
    int out[2], err[2], in[2] = {-1, -1}, keyfd, cfg_fd[SPAWN_CONFIGS];
    size_t n = 0, ncfg = 0, nargs = 0, cap, max_cfg;
    const char **argv;
    while (args[nargs]) {
        nargs++;
    }
    max_cfg = a->o->mcp_nconfigs < SPAWN_CONFIGS ? a->o->mcp_nconfigs : SPAWN_CONFIGS;
    cap = 40 + 2 * a->o->system_nappend + 2 * a->o->nskills + 2 * a->o->nprompt_templates + 2 * max_cfg + nargs;
    if (!(argv = malloc(cap * sizeof *argv))) {
        return -1;
    }
    argv[n++] = a->o->self;
    argv[n++] = "--db";
    argv[n++] = a->o->db;
    argv[n++] = "--workspace";
    argv[n++] = a->o->workspace;
    argv[n++] = "--model";
    argv[n++] = a->model;
    (void)snprintf(exec_s, sizeof exec_s, "%d", a->o->exec_seconds);
    argv[n++] = "--exec-timeout";
    argv[n++] = exec_s;
    if (a->o->context_window >= 0) {
        (void)snprintf(window_s, sizeof window_s, "%ld", a->o->context_window);
        argv[n++] = "--context-window";
        argv[n++] = window_s;
    }
    if (a->o->system_replace) {
        argv[n++] = "--system-prompt";
        argv[n++] = a->o->system_replace;
    }
    for (size_t k = 0; k < a->o->system_nappend; k++) {
        argv[n++] = "--append-system-prompt";
        argv[n++] = a->o->system_append[k];
    }
    if (a->o->tools) {
        argv[n++] = "--tools";
        argv[n++] = a->o->tools;
    }
    if (a->o->exclude_tools) {
        argv[n++] = "--exclude-tools";
        argv[n++] = a->o->exclude_tools;
    }
    if (a->o->no_tools) {
        argv[n++] = "--no-tools";
    }
    if (a->o->no_builtin_tools) {
        argv[n++] = "--no-builtin-tools";
    }
    if (a->o->no_mcp) {
        argv[n++] = "--no-mcp";
    }
    if (a->o->offline) {
        argv[n++] = "--offline";
    }
    if (a->trust_override == 1) {
        argv[n++] = "--approve";
    } else if (a->trust_override == 0) {
        argv[n++] = "--no-approve";
    }
    if (a->o->no_skills) {
        argv[n++] = "--no-skills";
    }
    if (a->o->no_prompt_templates) {
        argv[n++] = "--no-prompt-templates";
    }
    if (a->o->no_context_files) {
        argv[n++] = "--no-context-files";
    }
    for (size_t k = 0; k < a->o->nskills; k++) {
        argv[n++] = "--skill";
        argv[n++] = a->o->skills[k];
    }
    for (size_t k = 0; k < a->o->nprompt_templates; k++) {
        argv[n++] = "--prompt-template";
        argv[n++] = a->o->prompt_templates[k];
    }
    /* --mcp-config's servers, secrets and all, go as files only this child can
     * read (text_fd), not as text on its argv; it closes each once read (mcp.c). */
    for (size_t k = 0; k < max_cfg; k++) {
        if ((cfg_fd[ncfg] = text_fd(a->o->mcp_configs[k])) < 0) {
            close_fds(cfg_fd, ncfg);
            free(argv);
            return -1;
        }
        (void)snprintf(cfg_path[ncfg], sizeof cfg_path[ncfg], "/dev/fd/%d", cfg_fd[ncfg]);
        argv[n++] = "--mcp-config";
        argv[n++] = cfg_path[ncfg++];
    }
    if (a->o->strict_mcp) {
        argv[n++] = "--strict-mcp-config";
    }
    if (a->key_run[0]) { /* --key, or what replaced it: for requests to its provider only */
        pic_model km;
        char why[256];
        if (pic_model_resolve(a->model, &km, why, sizeof why) == 0 && strcmp(km.provider, a->key_run_provider) == 0) {
            argv[n++] = "--key";
            argv[n++] = a->key_run;
        }
    }
    /* A reply refused for its key comes back here as the swap prompt, its request left unfinished. */
    argv[n++] = "--hold-key-failures";
    ensure_level(a);
    if (a->think_level[0] && a->level[0]) { /* the session's choice, clamped to this model */
        argv[n++] = "--thinking";
        argv[n++] = a->level;
    }
    for (size_t k = 0; k < nargs; k++) {
        argv[n++] = args[k];
    }
    argv[n] = NULL;
    memset(c, 0, sizeof *c);
    c->in = c->out = c->err = -1;
    if (pipe(out) != 0) {
        close_fds(cfg_fd, ncfg);
        free(argv);
        return -1;
    }
    if (pipe(err) != 0) {
        close(out[0]);
        close(out[1]);
        close_fds(cfg_fd, ncfg);
        free(argv);
        return -1;
    }
    if (commands && pipe(in) != 0) {
        close(out[0]);
        close(out[1]);
        close(err[0]);
        close(err[1]);
        close_fds(cfg_fd, ncfg);
        free(argv);
        return -1;
    }
    /* Our ends must not leak into later children. */
    (void)fcntl(out[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err[0], F_SETFD, FD_CLOEXEC);
    if (commands) {
        (void)fcntl(in[1], F_SETFD, FD_CLOEXEC);
    }
    /* The credential store's master key, when this process has unlocked it,
     * goes to the child in a pipe it inherits (cred.h, pic_cred_handoff):
     * the child has no terminal to ask on, and argv, the environment's
     * values, the journal and files must never hold a key. Only this child
     * gets the fd (it is close-on-exec until the child clears that), and the
     * child closes it before it can start anything of its own. */
    keyfd = pic_cred_handoff();
    c->pid = fork();
    if (c->pid == 0) {
        int null = open("/dev/null", O_RDONLY);
        if (keyfd >= 0) {
            char num[16];
            (void)fcntl(keyfd, F_SETFD, 0);
            (void)snprintf(num, sizeof num, "%d", keyfd);
            (void)setenv("PIC_KEY_FD", num, 1);
        }
        for (size_t k = 0; k < ncfg; k++) {
            (void)fcntl(cfg_fd[k], F_SETFD, 0);
        }
        /* Its own session: no controlling terminal, so nothing it runs can
         * read the keyboard from under the interface. */
        (void)setsid();
        if (commands) {
            (void)dup2(in[0], STDIN_FILENO);
            close(in[0]);
        } else if (null >= 0) {
            (void)dup2(null, STDIN_FILENO);
        }
        (void)dup2(out[1], STDOUT_FILENO);
        (void)dup2(err[1], STDERR_FILENO);
        close(out[0]);
        close(out[1]);
        close(err[0]);
        close(err[1]);
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGPIPE, SIG_DFL);
        (void)setenv("PIC_HOOK_OWNER", hook_owner, 1);
        (void)setenv("PIC_ORIGIN", pic_store_origin_get(), 1); /* its conversations are this terminal's */
        if (*pic_store_parent_get()) {
            (void)setenv("PIC_PARENT", pic_store_parent_get(), 1);
        }
        execv(a->o->self, (char *const *)(void *)argv);
        _exit(127);
    }
    free(argv);
    if (keyfd >= 0) {
        close(keyfd);
    }
    close_fds(cfg_fd, ncfg);
    close(out[1]);
    close(err[1]);
    if (commands) {
        close(in[0]);
    }
    if (c->pid < 0) {
        close(out[0]);
        close(err[0]);
        if (commands) {
            close(in[1]);
        }
        return -1;
    }
    c->in = in[1];
    c->out = out[0];
    c->err = err[0];
    (void)fcntl(c->out, F_SETFL, fcntl(c->out, F_GETFL) | O_NONBLOCK);
    (void)fcntl(c->err, F_SETFL, fcntl(c->err, F_GETFL) | O_NONBLOCK);
    return 0;
}

static int spawn(app *a, app_child *c, const char *const *args) { return spawn_in(a, c, args, 0); }

/* Reads what is available; 1 when both pipes are closed. */
static int drain(app_child *c) {
    int fds[2] = {c->out, c->err};
    app_text *bufs[2] = {&c->outbuf, &c->errbuf};
    for (int i = 0; i < 2; i++) {
        char buf[8192];
        ssize_t n = -1; /* read() assigns it whenever the loop condition is reached */
        while (fds[i] >= 0 && (n = read(fds[i], buf, sizeof buf)) != 0) {
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break; /* EAGAIN: later */
            }
            (void)text_add(bufs[i], buf, (size_t)n);
        }
        if (fds[i] >= 0 && n == 0) {
            close(fds[i]);
            fds[i] = -1;
        }
    }
    c->out = fds[0];
    c->err = fds[1];
    return c->out < 0 && c->err < 0;
}

/* Runs pic with ARGS to the end; its stdout in *out (malloc'd). The exit
 * status, or -1. Stderr in *err (malloc'd) when ERR is given, else its first
 * line is shown as a notice. */
static int run_capture(app *a, const char *const *args, char **out, char **err) {
    app_child c;
    int status = 0;
    *out = NULL;
    if (err) {
        *err = NULL;
    }
    if (spawn(a, &c, args) != 0) {
        return -1;
    }
    while (!drain(&c)) {
        struct pollfd p[2] = {{c.out, POLLIN, 0}, {c.err, POLLIN, 0}};
        (void)poll(p, 2, 100);
        stop_check();
    }
    while (waitpid(c.pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (err) {
        *err = c.errbuf.buf ? c.errbuf.buf : strdup("");
    } else {
        if (c.errbuf.len) {
            notice(a, RED, "%.*s", (int)strcspn(c.errbuf.buf, "\n"), c.errbuf.buf);
        }
        free(c.errbuf.buf);
    }
    *out = c.outbuf.buf ? c.outbuf.buf : strdup("");
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int run_sync(app *a, const char *const *args, char **out) { return run_capture(a, args, out, NULL); }

/* SessionEnd for the conversations this interface's children began, when
 * hooks are configured: on leaving them (/new, /resume) and on exit. */
static void hook_end(app *a, const char *reason) {
    if (cl_hooks_configured()) {
        const char *args[] = {"hooks", "end", reason, NULL};
        char *out = NULL;
        (void)run_sync(a, args, &out);
        free(out);
    }
}

/* ---- "!" and "!!": a command the user runs ------------------------------ */

/* The command runs as `pic bash`, which journals it as Pi's bashExecution
 * message (so it survives a restart and reaches the model with the next
 * request unless it is "!!"). Its events are the output so far, then Pi's
 * bash response. */

static void bash_settle(app *a) {
    free(a->bash.cmd);
    free(a->bash.live);
    free(a->bash.final);
    free(a->bash.c.outbuf.buf);
    free(a->bash.c.errbuf.buf);
    if (a->bash.running) { /* the fds are only meaningful while it runs (the app starts zeroed) */
        if (a->bash.c.out >= 0) {
            close(a->bash.c.out);
        }
        if (a->bash.c.err >= 0) {
            close(a->bash.c.err);
        }
    }
    memset(&a->bash, 0, sizeof a->bash);
    a->bash.c.in = a->bash.c.out = a->bash.c.err = -1;
}

static int drop_unfinished(app *a);
static void kp_show(app *a);
static void au_open(app *a, const char *note);
static void mc_command(app *a, const char *arg);
static void mc_key(app *a, const tui_key *k);
static void mc_tick(app *a);
static void ag_command(app *a, const char *arg);
static void ag_key(app *a, const tui_key *k);
static void au_build(app *a);
static void key_chosen(app *a, const char *id);

static void fw_stop(app *a);

static int bash_start(app *a, const char *cmd, int no_context) {
    const char *args[10];
    int n = 0;
    fw_stop(a); /* the follower would draw this interface's own command as another pic's */
    bash_settle(a);
    if (a->unfinished[0] && drop_unfinished(a) != 0) {
        return -1;
    }
    args[n++] = "--json";
    args[n++] = "bash";
    if (no_context) {
        args[n++] = "--no-context";
    }
    if (a->conversation[0]) {
        args[n++] = "--session";
        args[n++] = a->conversation;
    }
    args[n++] = cmd;
    args[n] = NULL;
    if (spawn(a, &a->bash.c, args) != 0) {
        bash_settle(a);
        return -1;
    }
    a->bash.running = 1;
    a->bash.no_context = no_context;
    a->bash.cmd = strdup(cmd);
    return 0;
}

/* Esc on a running command: SIGINT (pic bash cancels and journals it); Esc
 * again, or a grace period, SIGTERM and then SIGKILL. */
static void bash_cancel(app *a) {
    if (!a->bash.running) {
        return;
    }
    if (!a->bash.cancelled) {
        a->bash.cancelled = 1;
        a->bash.kill_at = now_ms() + 5000;
        (void)kill(a->bash.c.pid, SIGINT);
    } else if (a->bash.kill_level < 2) {
        (void)kill(a->bash.c.pid, ++a->bash.kill_level == 1 ? SIGTERM : SIGKILL);
        a->bash.kill_at = now_ms() + 2000;
    }
}

static void bash_event(app *a, const char *ev) {
    char *type = jget(a, ev, "$.type");
    if (type && strcmp(type, "bash_execution_update") == 0) {
        free(a->bash.live);
        a->bash.live = jget(a, ev, "$.output");
    } else if (type && strcmp(type, "response") == 0 && jnum(a, ev, "$.success")) {
        char *conv = jget(a, ev, "$.data.conversation"), *code = jget(a, ev, "$.data.exitCode");
        free(a->bash.final);
        a->bash.final = jget(a, ev, "$.data.output");
        a->bash.has_exit = code != NULL;
        a->bash.exit_code = code ? atoi(code) : 0;
        a->bash.cancelled = a->bash.cancelled || jnum(a, ev, "$.data.cancelled") == 1;
        a->bash.got_resp = 1;
        if (conv && *conv) {
            (void)snprintf(a->conversation, sizeof a->conversation, "%s", conv);
        }
        free(conv);
        free(code);
    }
    free(type);
}

/* Reads the events so far and, when pic bash has exited, commits the block. */
static void bash_pump(app *a) {
    int status = 0, code;
    tui_bash b;
    app_text *ob = &a->bash.c.outbuf;
    size_t used = 0;
    if (!a->bash.running) {
        return;
    }
    (void)drain(&a->bash.c);
    while (ob->buf && used < ob->len) {
        char *nl = memchr(ob->buf + used, '\n', ob->len - used);
        if (!nl) {
            break;
        }
        *nl = '\0';
        bash_event(a, ob->buf + used);
        used = (size_t)(nl - ob->buf) + 1;
    }
    if (used) {
        memmove(ob->buf, ob->buf + used, ob->len - used);
        ob->len -= used;
        ob->buf[ob->len] = '\0';
    }
    if (waitpid(a->bash.c.pid, &status, WNOHANG) != a->bash.c.pid) {
        if (a->bash.cancelled && a->bash.kill_level < 2 && now_ms() > a->bash.kill_at) {
            bash_cancel(a);
        }
        return;
    }
    (void)drain(&a->bash.c);
    if (ob->len) { /* a last line with no newline */
        bash_event(a, ob->buf);
    }
    if (!a->bash.got_resp) { /* it never answered: nothing was journaled */
        if (a->bash.c.errbuf.len) {
            notice(a, RED, "%.*s", (int)strcspn(a->bash.c.errbuf.buf, "\n"), a->bash.c.errbuf.buf);
        }
        if (!a->bash.cancelled) {
            notice(a, RED, "pic: the command was not run (exit %d)", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
            bash_settle(a);
            return;
        }
    }
    code = a->bash.has_exit ? a->bash.exit_code : a->bash.cancelled ? 0 : 1;
    b = (tui_bash){a->bash.cmd, a->bash.final ? a->bash.final : a->bash.live ? a->bash.live : "",
                   a->bash.cancelled ? TUI_BASH_CANCELLED : TUI_BASH_DONE, code, a->bash.no_context};
    commit_bash(a, &b);
    bash_settle(a);
}

/* A message starting with "!" or "!!": run the rest as a command (Pi's handler
 * in interactive-mode.ts). 1 when it was handled. */
static int run_bang(app *a, const char *msg) {
    int excluded = msg[0] == '!' && msg[1] == '!';
    const char *cmd = msg + (excluded ? 2 : 1);
    size_t n;
    char *copy;
    if (msg[0] != '!') {
        return 0;
    }
    cmd += strspn(cmd, " \t\n");
    n = strlen(cmd);
    while (n > 0 && strchr(" \t\n", cmd[n - 1])) {
        n--;
    }
    if (n == 0) {
        return 1; /* a lone "!" is nothing: not a message to the model */
    }
    if (a->working || a->bash.running) { /* held with the other follow-ups; run_queued runs it when the journal is free */
        if (a->nqueue < MAX_QUEUED) {
            a->queue[a->nqueue++] = strdup(msg);
        } else {
            notice(a, YELLOW, "Warning: too many queued messages; the command was not queued");
            tui_editor_set(a->ed, msg);
        }
        return 1;
    }
    copy = strndup(cmd, n);
    if (!copy || bash_start(a, copy, excluded) != 0) {
        notice(a, RED, "pic: could not run the command: %s", strerror(errno));
    }
    free(copy);
    return 1;
}

/* ---- requests and their events ----------------------------------------- */

/* A file descriptor holding IM's bytes, at offset 0: an unlinked temporary
 * file, so ask's --image reads it as /dev/fd/N and nothing stays on disk. -1
 * when it cannot be made. */
static int image_fd(const tui_attachment *im) {
    FILE *f = tmpfile();
    int fd = -1;
    if (!f) {
        return -1;
    }
    if (fwrite(im->data, 1, im->len, f) == im->len && fflush(f) == 0 && (fd = dup(fileno(f))) >= 0 &&
        lseek(fd, 0, SEEK_SET) != 0) {
        close(fd);
        fd = -1;
    }
    (void)fclose(f);
    return fd;
}

static void reset_screen(app *a);

/* The request's key is in the credential store and this process has not
 * unlocked it: the passphrase is asked in place (the request child has no
 * terminal, and gets the key by pic_cred_handoff), and the request, held
 * meanwhile, starts once the store opens. 1 when it is held. */
enum { AFTER_SEND, AFTER_RESUME, AFTER_COMPACT, AFTER_RC, AFTER_ENDPOINT }; /* what waits for the store: a message, /resume's request, /compact, /rc, a new endpoint's key */
static void login_hold(app *a, const char *provider, int after, const char *msg, const tui_attachment *images,
                       size_t nimages);

static int request_locked(app *a, const char *model, int after, const char *msg, const tui_attachment *images,
                          size_t nimages) {
    pic_model m;
    char err[256];
    if (pic_model_resolve(model, &m, err, sizeof err) != 0 || !pic_cred_needs_unlock(m.provider, m.key_env, m.key_literal) ||
        pic_cred_quiet(err, sizeof err) != 1) { /* a kept key opens it unasked; a refusal is the request's error */
        return 0;
    }
    login_hold(a, m.provider, after, msg, images, nimages);
    return 1;
}

static void request_started(app *a, const char *what);
static void login_open(app *a, const char *provider, const char *why);
static void login_begin(app *a, const char *provider, int oauth);

/* The request's provider needs a credential and has none: the login choice
 * opens instead of a request that would fail (the message stays in the
 * editor). 1 when it opened. */
static int needs_login(app *a, const char *model) {
    pic_model m;
    char err[256], why[200];
    if (pic_model_resolve(model, &m, err, sizeof err) != 0 || !m.key_env[0] ||
        pic_cred_source_of(m.provider, m.key_env, m.key_literal) != PIC_CRED_NONE) {
        return 0;
    }
    (void)snprintf(why, sizeof why, "%s has no credential: %s is not set and nothing is stored.", m.provider, m.key_env);
    notice(a, YELLOW, "%s has no key yet: log in below, or Esc then /model to pick another model (your message stays).",
           m.provider);
    login_open(a, m.provider, why);
    return 1;
}

static void fw_stop(app *a);
static int ext_send(app *a, const char *type, const char *msg);

/* A request child (a->run); the follower stops first, so its events are not shown twice. */
static int run_spawn(app *a, const char *const *args, int commands) {
    fw_stop(a);
    return spawn_in(a, &a->run, args, commands);
}

static void start_request(app *a, const char *msg, const tui_attachment *images, size_t nimages) {
    const char *args[12 + 2 * PIC_REQUEST_IMAGES];
    char paths[PIC_REQUEST_IMAGES][24];
    int fds[PIC_REQUEST_IMAGES], n = 0, nfd = 0, bad = 0;
    if (a->ext_running && !nimages) { /* a request from elsewhere runs: this goes to it, as a steer */
        if (ext_send(a, "steer", msg) != 0) {
            tui_editor_set(a->ed, msg);
        }
        return;
    }
    if (needs_login(a, a->model)) {
        tui_editor_set(a->ed, msg);
        return;
    }
    if (request_locked(a, a->model, AFTER_SEND, msg, images, nimages)) {
        return;
    }
    if (!a->conversation[0] && !a->name[0] && !a->conv_title[0]) { /* pic's rule, until it says (load_title) */
        char *line = pic_one_line(msg, 60);
        if (line && *line) {
            (void)snprintf(a->conv_title, sizeof a->conv_title, "%s", line);
            a->title_guess = 1;
        }
        free(line);
    }
    args[n++] = "--json";
    if (!a->conversation[0] && a->pending_name[0]) {
        args[n++] = "--name";
        args[n++] = a->pending_name;
    }
    if (a->perm_next[0]) { /* the conversation's mode from this request on */
        args[n++] = "--permission-mode";
        args[n++] = a->perm_next;
    }
    args[n++] = "--commands";
    args[n++] = "ask";
    if (a->conversation[0]) {
        args[n++] = "--session";
        args[n++] = a->conversation;
    } else if (a->o->new_id) {
        args[n++] = "--session-id";
        args[n++] = a->o->new_id;
    }
    for (size_t i = 0; i < nimages && nfd < PIC_REQUEST_IMAGES; i++) {
        if ((fds[nfd] = image_fd(&images[i])) < 0) {
            bad = 1;
            break;
        }
        (void)snprintf(paths[nfd], sizeof paths[nfd], "/dev/fd/%d", fds[nfd]);
        args[n++] = "--image";
        args[n++] = paths[nfd++];
    }
    args[n++] = msg;
    args[n] = NULL;
    if (bad) {
        for (int i = 0; i < nfd; i++) {
            close(fds[i]);
        }
        notice(a, RED, "pic: could not hold the attached images: %s", strerror(errno));
        return;
    }
    if (a->unfinished[0] && drop_unfinished(a) != 0) { /* a new message leaves the interrupted one, as Pi's does */
        for (int i = 0; i < nfd; i++) {
            close(fds[i]);
        }
        tui_editor_set(a->ed, msg);
        return;
    }
    commit_user(a, msg);
    {
        size_t shown_imgs = nimages < PIC_REQUEST_IMAGES ? nimages : PIC_REQUEST_IMAGES;
        for (size_t i = 0; i < shown_imgs; i++) {
            commit_image(a, images[i].data, images[i].len, pic_image_sniff(images[i].data, images[i].len), NULL);
        }
        free(a->last_msg);
        a->last_msg = strdup(msg);
        n = run_spawn(a, args, 1);
        for (int i = 0; i < nfd; i++) {
            close(fds[i]);
        }
        if (n != 0) {
            a->skip_user_imgs = 0;
            notice(a, RED, "pic: could not start the request: %s", strerror(errno));
            return;
        }
        a->pending_name[0] = '\0';
        if (a->perm_next[0]) { /* the request gives it to the conversation; the footer reads it back */
            (void)snprintf(a->perm, sizeof a->perm, "%s", a->perm_next);
            a->perm_next[0] = '\0';
            a->perm_conv[0] = '\0';
            a->ask_at = 0;
        }
        {
            char what[PATH_MAX + 8];
            (void)snprintf(what, sizeof what, "pic --json ask %.200s", msg);
            request_started(a, what);
            a->skip_user_imgs = shown_imgs;
        }
    }
}

/* Drops the interrupted request (pic cancel journals it, as Esc's abort
 * would have): its prompt stays in the conversation, its reply never comes.
 * 0 when dropped. */
static int drop_unfinished(app *a) {
    const char *args[] = {"cancel", a->unfinished, NULL};
    char *out = NULL;
    int rc = run_sync(a, args, &out);
    free(out);
    if (rc != 0) {
        notice(a, RED, "pic: could not drop the interrupted request");
        return -1;
    }
    a->unfinished[0] = '\0';
    a->kp.on = 0;
    a->kp.wait_until = 0;
    notice(a, DIM, "interrupted request dropped");
    return 0;
}

/* Read the resume offer from a session row, unless a process still owns it. */
static int read_unfinished(app *a, const char *line) {
    if (jnum(a, line, "$.live") == 1) {
        return 0;
    }
    char *pending = jget(a, line, "$.pending");
    if (!pending || !*pending) {
        free(pending);
        return 0;
    }
    char *model = jget(a, line, "$.pendingModel");
    (void)snprintf(a->unfinished, sizeof a->unfinished, "%s", pending);
    (void)snprintf(a->unfinished_model, sizeof a->unfinished_model, "%s", model ? model : "");
    free(model);
    free(pending);
    return 1;
}

/* A request a crashed child or another process left behind may not have
 * reached the follower. Ask for this conversation's state after a refusal. */
static int find_unfinished(app *a) {
    const char *args[] = {"sessions", "--json", NULL};
    char *out = NULL;
    int found = 0;
    if (!a->conversation[0] || run_sync(a, args, &out) != 0) {
        free(out);
        return 0;
    }
    for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
        nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        if (jget_is(a, line, "$.id", a->conversation)) {
            found = read_unfinished(a, line);
            break;
        }
    }
    free(out);
    return found;
}

/* Finishes the interrupted request here, as `pic run --session` does: with
 * the model and thinking level it was admitted with, its events shown as a
 * request's. */
static void resume_unfinished(app *a) {
    const char *args[] = {"--json", "--commands", "run", "--session", a->conversation, NULL};
    if (request_locked(a, a->unfinished_model[0] ? a->unfinished_model : a->model, AFTER_RESUME, "", NULL, 0)) {
        return; /* its own model's key; it resumes once the store opens */
    }
    if (run_spawn(a, args, 1) != 0) {
        notice(a, RED, "pic: could not resume the request: %s", strerror(errno));
        return;
    }
    request_started(a, "pic --json run --session");
    a->skip_user_imgs = (size_t)-1; /* app_show_history already drew the resumed user prompt's images */
    a->resuming = 1; /* the offer stands until the request has ended */
}

/* Pi's /compact: at once, in a child whose events (compaction_start and
 * _end) show it running and its result; Esc stops it as it does a reply. */
static void compact_start(app *a, const char *focus) {
    const char *args[] = {"--json", "compact", "--now", a->conversation, *focus ? focus : NULL, NULL};
    if (!a->conversation[0]) {
        notice(a, RED, "Nothing to compact (session too small)");
        return;
    }
    if (request_locked(a, a->model, AFTER_COMPACT, focus, NULL, 0)) {
        return;
    }
    if (run_spawn(a, args, 0) != 0) {
        notice(a, RED, "pic: could not start the compaction: %s", strerror(errno));
        return;
    }
    request_started(a, "pic --json compact --now");
    a->compacting = 1;
}

static void term_status_set(app *a, const char *state, const char *kind, const char *msg) {
    if (!a->prog_status_on) {
        return;
    }
    tui_term_program_status_write(STDOUT_FILENO, state, kind, msg);
    a->prog_done_shown = strcmp(state, "done") == 0 || strcmp(state, "error") == 0;
}

static void term_status_restore(app *a) {
    if (a->ov == OV_APPROVE) {
        term_status_set(a, "blocked", "permission", a->ov_title[0] ? a->ov_title : "approval needed");
    } else if (a->ov == OV_ASK) {
        const char *bkind = (strstr(a->ov_title, "Allow") || strstr(a->ov_title, "permission") ||
                             strstr(a->ov_title, "Permission"))
                                ? "permission"
                                : "question";
        term_status_set(a, "blocked", bkind, a->ov_title[0] ? a->ov_title : "input needed");
    } else if (a->pt.on && strcmp(a->pt.state, "requires_action") == 0) {
        term_status_set(a, "blocked", "permission",
                        a->pt.perm_title[0] ? a->pt.perm_title : "permission required");
    } else if (a->working || a->bash.running || (a->pt.on && strcmp(a->pt.state, "running") == 0)) {
        term_status_set(a, "working", NULL, NULL);
    } else {
        term_status_set(a, "idle", NULL, NULL);
    }
}

/* The bookkeeping of a request or portal turn's terminal progress and OSC 7501 status. */
static void sync_progress(app *a) {
    int busy = a->working || (a->pt.on && strcmp(a->pt.state, "running") == 0);
    int blocked = (a->ov == OV_ASK || a->ov == OV_APPROVE) ||
                  (a->pt.on && strcmp(a->pt.state, "requires_action") == 0);
    tui_term_progress_write(STDOUT_FILENO, a->show_progress && busy);
    if (busy && !blocked) {
        term_status_set(a, "working", NULL, NULL);
    }
}

static void request_started(app *a, const char *what) {
    child_pid = a->run.pid;
    a->run.proc = cl_proc_start("tui-request", what, (long)a->run.pid);
    a->working = 1;
    sync_progress(a);
    a->turn_t0 = now_ms();
    a->done_kind = 0;
    a->interrupted = a->seen_end = 0;
    a->abort_sent = a->clear_sent = a->clear_notice = 0;
    a->skip_user = 1;
    a->skip_user_imgs = 0;
    a->finishing = 0;
    a->status[0] = '\0';
    a->retried = a->retry_n = 0;
    (void)thinking_hidden(a);
}

/* A line of Pi's RPC commands to the running request: 0 when it was written. */
static int send_command(app *a, const char *json) {
    size_t n = strlen(json), at = 0;
    ssize_t w = 0;
    if (a->run.in < 0) {
        return -1;
    }
    /* A line with an image is megabytes: the child reads while this writes. A
     * full pipe is a stuck child. */
    while (at < n && (w = write(a->run.in, json + at, n - at)) > 0) {
        at += (size_t)w;
    }
    if (at == n) {
        w = write(a->run.in, "\n", 1);
    }
    if (w < 0) {
        close(a->run.in);
        a->run.in = -1;
        return -1;
    }
    return 0;
}

/* {"type":TYPE,"message":MSG} as a line, MSG JSON-escaped through SQLite. */
static int send_message(app *a, const char *type, const char *msg, const tui_attachment *images, size_t nimages) {
    sqlite3_stmt *q = NULL;
    app_text arr = {NULL, 0, 0};
    int rc = -1;
    if (a->run.in < 0 ||
        sqlite3_prepare_v2(a->db, "SELECT json_object('type', ?1, 'message', ?2, 'images', json(?3))", -1, &q, NULL) !=
            SQLITE_OK) {
        return -1;
    }
    /* Pi's ImageContent blocks: {"type":"image","data":BASE64,"mimeType":TYPE}; both are plain. */
    (void)text_add(&arr, "[", 1);
    for (size_t i = 0; i < nimages; i++) {
        const char *mime = pic_image_sniff(images[i].data, images[i].len);
        char *b64 = malloc(4 * ((images[i].len + 2) / 3) + 1);
        if (!b64 || !mime) {
            free(b64);
            free(arr.buf);
            sqlite3_finalize(q);
            return -1;
        }
        (void)pic_base64_encode(images[i].data, images[i].len, b64);
        const char *head = i ? ",{\"type\":\"image\",\"data\":\"" : "{\"type\":\"image\",\"data\":\"",
                   *mid = "\",\"mimeType\":\"", *tail = "\"}";
        (void)text_add(&arr, head, strlen(head));
        (void)text_add(&arr, b64, strlen(b64));
        (void)text_add(&arr, mid, strlen(mid));
        (void)text_add(&arr, mime, strlen(mime));
        (void)text_add(&arr, tail, strlen(tail));
        free(b64);
    }
    (void)text_add(&arr, "]", 1);
    sqlite3_bind_text(q, 1, type, -1, SQLITE_STATIC);
    sqlite3_bind_text(q, 2, msg, -1, SQLITE_STATIC);
    sqlite3_bind_text(q, 3, arr.buf ? arr.buf : "[]", -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_ROW) {
        rc = send_command(a, (const char *)sqlite3_column_text(q, 0));
    }
    sqlite3_finalize(q);
    free(arr.buf);
    return rc;
}

static void block_free(toolblk *b) {
    free(b->title);
    free(b->diff);
    free(b->output);
    free(b->content);
    free(b->calls);
    for (int i = 0; i < b->nnested; i++) {
        free(b->nested[i].what);
    }
    free(b->nested);
    for (int i = 0; i < b->nimgs; i++) {
        free(b->imgs[i].data);
        free(b->imgs[i].mime);
        free(b->imgs[i].filename);
    }
    free(b->imgs);
    memset(b, 0, sizeof *b);
}

static void block_lines(const toolblk *b, int expanded, size_t cols, tui_lines *out) {
    tui_tool t = {b->name, b->title ? b->title : "", b->diff, b->output, b->state,
                  b->state == TUI_TOOL_PENDING ? now_ms() - b->start_ms : b->took_ms, b->content, b->calls};
    (void)tui_tool_lines(&t, expanded, cols > 2 ? cols : 2, out);
}

/* Commits the finished blocks at the front, in the state ctrl+o has now; a
 * pending one holds back the rest so the order is kept. force: all of them
 * (the request is over: a pending one never finished and is dropped). */
static void blocks_flush(app *a, int force) {
    int n = 0;
    while (n < a->nblocks && (a->blocks[n].state != TUI_TOOL_PENDING || force)) {
        if (a->blocks[n].state != TUI_TOOL_PENDING) {
            const toolblk *b = &a->blocks[n];
            tui_tool t = {b->name, b->title ? b->title : "", b->diff, b->output, b->state, b->took_ms, b->content, b->calls};
            commit_tool(a, &t);
            for (int k = 0; k < b->nimgs; k++) {
                commit_image(a, b->imgs[k].data, b->imgs[k].len, b->imgs[k].mime, b->imgs[k].filename);
            }
        }
        block_free(&a->blocks[n]);
        n++;
    }
    if (a->nblocks > n) {
        memmove(a->blocks, a->blocks + n, (size_t)(a->nblocks - n) * sizeof *a->blocks);
    }
    a->nblocks -= n;
}

/* What a call acts on, from its arguments: bash's command, read's path and
 * range, write's path and size, edit's path, the pattern of find and grep. */
static void tool_title(app *a, const char *ev, const char *name, char *out, size_t cap) {
    char *cmd = jget(a, ev, "$.args.command"), *path = jget(a, ev, "$.args.path"),
         *pattern = jget(a, ev, "$.args.pattern"), *content = jget(a, ev, "$.args.content");
    long long offset = jnum(a, ev, "$.args.offset"), limit = jnum(a, ev, "$.args.limit"),
              timeout = jnum(a, ev, "$.args.timeout");
    size_t n = 0;
    out[0] = '\0';
    if (strcmp(name, "bash") == 0) {
        n = (size_t)snprintf(out, cap, "$ %s", cmd ? cmd : "...");
        if (timeout > 0 && n < cap) {
            (void)snprintf(out + n, cap - n, " (timeout %llds)", timeout);
        }
    } else if (strcmp(name, "read") == 0) {
        n = (size_t)snprintf(out, cap, "%s", path ? path : "");
        if ((offset > 0 || limit > 0) && n < cap) {
            if (limit > 0) {
                (void)snprintf(out + n, cap - n, ":%lld-%lld", offset > 0 ? offset : 1, (offset > 0 ? offset : 1) + limit - 1);
            } else {
                (void)snprintf(out + n, cap - n, ":%lld", offset);
            }
        }
    } else if (strcmp(name, "write") == 0) {
        size_t len = content ? strlen(content) : 0, lines = 0;
        char size[24];
        for (size_t i = 0; i < len; i++) {
            lines += content[i] == '\n';
        }
        lines += len > 0 && content[len - 1] != '\n';
        tui_fmt_size(len, size, sizeof size);
        (void)snprintf(out, cap, "%s (%zu %s, %s)", path ? path : "", lines, lines == 1 ? "line" : "lines", size);
    } else if (strcmp(name, "agent") == 0) {
        char *har = jget(a, ev, "$.args.harness"), *nm = jget(a, ev, "$.args.name"), *ttl = jget(a, ev, "$.args.title"),
             *pm = jget(a, ev, "$.args.permissionMode"), *md = jget(a, ev, "$.args.mode"), *ctx = jget(a, ev, "$.args.context");
        char c_h[64], c_slug[80], c_pm[32], c_md[32];
        const char *h = har && *har ? har : "pic";
        const char *kind = strcmp(h, "pic") == 0 ? (ctx && strcmp(ctx, "fork") == 0 ? "subagent (fork)" : "subagent") : "subharness";
        ag_sanitize_1line(h, c_h, sizeof c_h, 32);
        ag_sanitize_1line(nm && *nm ? nm : ttl && *ttl ? ttl : "", c_slug, sizeof c_slug, 40);
        ag_sanitize_1line(pm && *pm ? pm : "read-only", c_pm, sizeof c_pm, 24);
        ag_sanitize_1line(md && *md ? md : "follow_up", c_md, sizeof c_md, 24);
        (void)snprintf(out, cap, "%s %s%s%s \xc2\xb7 %s \xc2\xb7 %s", kind, c_h[0] ? c_h : "pic",
                       c_slug[0] ? "/" : "", c_slug, c_pm, c_md);
        free(har);
        free(nm);
        free(ttl);
        free(pm);
        free(md);
        free(ctx);
    } else if (strcmp(name, "agent_inspect") == 0) {
        char *aid = jget(a, ev, "$.args.id"), c_id[80];
        ag_sanitize_1line(aid && *aid ? aid : "all", c_id, sizeof c_id, 64);
        (void)snprintf(out, cap, "%s", c_id);
        free(aid);
    } else if (strcmp(name, "agent_steer") == 0) {
        char *aid = jget(a, ev, "$.args.id"), *deliv = jget(a, ev, "$.args.delivery"), *intr = jget(a, ev, "$.args.interrupt");
        char c_id[80];
        int is_q = (deliv && strcmp(deliv, "queue") == 0) || (!deliv && intr && (strcmp(intr, "0") == 0 || strcmp(intr, "false") == 0));
        ag_sanitize_1line(aid ? aid : "", c_id, sizeof c_id, 64);
        (void)snprintf(out, cap, "%s -> %s", is_q ? "queue" : "steer", c_id);
        free(aid);
        free(deliv);
        free(intr);
    } else if (strcmp(name, "agent_stop") == 0) {
        char *aid = jget(a, ev, "$.args.id"), *act = jget(a, ev, "$.args.action"), c_id[80];
        ag_sanitize_1line(aid ? aid : "", c_id, sizeof c_id, 64);
        (void)snprintf(out, cap, "%s -> %s", act && strcmp(act, "cancel") == 0 ? "cancel" : "terminate", c_id);
        free(aid);
        free(act);
    } else if (strcmp(name, "agent_permission") == 0) {
        char *aid = jget(a, ev, "$.args.id"), *dec = jget(a, ev, "$.args.decision"), c_id[80], c_dec[32];
        ag_sanitize_1line(aid ? aid : "", c_id, sizeof c_id, 64);
        ag_sanitize_1line(dec ? dec : "decide", c_dec, sizeof c_dec, 24);
        (void)snprintf(out, cap, "%s -> %s", c_dec, c_id);
        free(aid);
        free(dec);
    } else if (pattern) {
        (void)snprintf(out, cap, "%s%s%s", pattern, path ? " in " : "", path ? path : "");
    } else {
        (void)snprintf(out, cap, "%s", cmd ? cmd : path ? path : "");
    }
    free(cmd);
    free(path);
    free(pattern);
    free(content);
}

/* The file an edit touches (workspace-relative paths resolved), up to 8 MB; NULL when unreadable. */
static char *edit_file(app *a, const char *ev) {
    char *path = jget(a, ev, "$.args.path"), full[PATH_MAX * 2], *buf = NULL;
    FILE *f;
    long n;
    if (!path) {
        return NULL;
    }
    (void)snprintf(full, sizeof full, "%s%s%s", path[0] == '/' ? "" : a->o->workspace, path[0] == '/' ? "" : "/", path);
    free(path);
    f = fopen(full, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && n <= 8L << 20 && fseek(f, 0, SEEK_SET) == 0 &&
        (buf = malloc((size_t)n + 1)) != NULL) {
        if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        } else {
            buf[n] = '\0';
        }
    }
    (void)fclose(f);
    return buf;
}

static long count_lines(const char *s) {
    long n = 1;
    for (; *s; s++) {
        n += *s == '\n';
    }
    return n;
}

/* The 1-based line of the first occurrence of needle in hay; 0 when absent or empty. */
static long line_of(const char *hay, const char *needle) {
    const char *at = *needle ? strstr(hay, needle) : NULL;
    long n = 1;
    if (!at) {
        return 0;
    }
    for (; hay < at; hay++) {
        n += *hay == '\n';
    }
    return n;
}

/* An edit's diff, one hunk per replacement ({oldText,newText} in edits[], or at the top level),
 * with Pi's line numbers when the file can be read: old lines by the file as it was, new lines
 * shifted by the earlier replacements. The tool has usually not run yet; when it has, the
 * replacement is found by its new text instead. */
static char *edit_diff(app *a, const char *ev) {
    app_text all = {NULL, 0, 0};
    char *file = edit_file(a, ev);
    long delta = 0, total = 0;
    int width = 0;
    for (int pass = 0; pass < 2; pass++) {
        delta = 0;
        for (int i = 0; i < 64; i++) {
            char key[2][48], *old, *new_;
            (void)snprintf(key[0], sizeof key[0], "$.args.edits[%d].oldText", i);
            (void)snprintf(key[1], sizeof key[1], "$.args.edits[%d].newText", i);
            old = jget(a, ev, key[0]);
            new_ = jget(a, ev, key[1]);
            if (i == 0 && !old && !new_) {
                old = jget(a, ev, "$.args.oldText");
                new_ = jget(a, ev, "$.args.newText");
            }
            if (old || new_) {
                const char *o = old ? old : "", *n = new_ ? new_ : "";
                if (pass == 0) {
                    total += count_lines(n) - count_lines(o);
                } else {
                    long ol = file ? line_of(file, o) : 0, nl;
                    char *d;
                    if (file && !ol) { /* already applied: the new text is in the file */
                        long at = line_of(file, n);
                        nl = at;
                        ol = at ? at - delta : 0;
                    } else {
                        nl = ol + delta;
                    }
                    d = tui_diff_numbered(o, n, ol ? ol : 1, nl ? nl : 1, ol ? width : 0);
                    if (d && *d) {
                        if (all.len) {
                            (void)text_add(&all, "\n \xe2\x80\xa6\n", 6);
                        }
                        (void)text_add(&all, d, strlen(d));
                    }
                    free(d);
                }
                delta += count_lines(n) - count_lines(o);
            }
            free(old);
            free(new_);
            if (!old && !new_) {
                break;
            }
        }
        if (pass == 0) {
            long fl = file ? count_lines(file) : 0, big = fl + (total > 0 ? total : 0);
            for (width = 1; big >= 10; big /= 10) {
                width++;
            }
            total = 0;
        }
    }
    free(file);
    return all.buf;
}

/* The pending block of call ID, or NULL. */
static toolblk *pending_block(app *a, const char *id) {
    for (int i = 0; id && i < a->nblocks; i++) {
        if (a->blocks[i].state == TUI_TOOL_PENDING && strcmp(a->blocks[i].id, id) == 0) {
            return &a->blocks[i];
        }
    }
    return NULL;
}

/* B's calls as lines (Pi's codemode row): a mark, the tool and its arguments, how long it took. */
static void nested_lines(toolblk *b) {
    app_text t = {NULL, 0, 0};
    for (int i = 0; i < b->nnested; i++) {
        const nestcall *c = &b->nested[i];
        char dur[32] = "";
        static const char *const marks[] = {"\xe2\x80\xa6", "\xe2\x9c\x93", "\xe2\x9c\x97"};
        if (c->state != TUI_TOOL_PENDING) {
            if (c->ms < 1000) {
                (void)snprintf(dur, sizeof dur, " %ldms", c->ms);
            } else {
                (void)snprintf(dur, sizeof dur, " %.1fs", (double)c->ms / 1000.0);
            }
        }
        (void)(text_add(&t, marks[c->state], strlen(marks[c->state])) || text_add(&t, " ", 1) ||
               text_add(&t, c->what, strlen(c->what)) || text_add(&t, dur, strlen(dur)) || text_add(&t, "\n", 1));
    }
    free(b->calls);
    b->calls = t.buf;
}

/* A call a script made: a line of its script's block, not a block of its own (Pi's renderer). */
static int nested_event(app *a, const char *ev, int start) {
    char *parent = jget(a, ev, "$.parentToolCallId"), *id = jget(a, ev, "$.toolCallId");
    toolblk *b = pending_block(a, parent);
    int handled = parent != NULL;
    if (b && id && start) {
        nestcall *grown = realloc(b->nested, (size_t)(b->nnested + 1) * sizeof *grown);
        char *name = jget(a, ev, "$.toolName"), *args = jget(a, ev, "$.args"), what[200];
        if (grown) {
            nestcall *c = &grown[b->nnested];
            b->nested = grown;
            memset(c, 0, sizeof *c);
            (void)snprintf(c->id, sizeof c->id, "%s", id);
            (void)snprintf(what, sizeof what, "%s %.80s%s", name ? name : "tool", args ? args : "",
                           args && strlen(args) > 80 ? "..." : "");
            c->what = strdup(what);
            c->start_ms = now_ms();
            if (c->what) {
                b->nnested++;
            }
        }
        free(name);
        free(args);
    } else if (b && id) {
        for (int i = 0; i < b->nnested; i++) {
            if (strcmp(b->nested[i].id, id) == 0 && b->nested[i].state == TUI_TOOL_PENDING) {
                b->nested[i].state = jnum(a, ev, "$.isError") ? TUI_TOOL_ERROR : TUI_TOOL_OK;
                b->nested[i].ms = now_ms() - b->nested[i].start_ms;
            }
        }
    }
    if (b) {
        nested_lines(b);
    }
    free(parent);
    free(id);
    return handled;
}

/* The footer's permission mode: the conversation's, or the one its next request gives it; NULL
 * for allow, which says nothing. */
static const char *perm_shown(const app *a) {
    const char *m = a->perm_next[0] ? a->perm_next : strcmp(a->perm_conv, a->conversation) == 0 || !a->perm_conv[0] ? a->perm : "";
    return m[0] && strcmp(m, "allow") != 0 ? m : NULL;
}

/* /permissions [MODE]: the conversation's permission mode and the tools allowed for it, or MODE
 * set (set_permission_mode); before the first message, MODE goes with it. */
static void permissions_command(app *a, const char *arg) {
    static const char *const modes[] = {"allow", "ask-edits", "ask-all", "read-only"};
    char err[PIC_ERR_CAP] = "", *data, *m;
    const char *norm = arg && strcmp(arg, "ask-user") == 0 ? "ask-all" : arg;
    int ok = !*norm;
    for (size_t i = 0; i < 4; i++) {
        ok |= strcmp(norm, modes[i]) == 0;
    }
    if (!ok) {
        notice(a, RED, "/permissions takes allow, ask-edits, ask-all or read-only");
        return;
    }
    if (*norm && !a->conversation[0]) {
        (void)snprintf(a->perm_next, sizeof a->perm_next, "%s", norm);
        notice(a, DIM, "permission mode %s, from this conversation's first message", norm);
        return;
    }
    if (!*norm && !a->conversation[0] && a->perm_next[0]) {
        const char *mode = a->perm_next;
        const char *what = strcmp(mode, "ask-edits") == 0 ? ": asks before writes and edits"
                           : strcmp(mode, "ask-all") == 0 ? ": asks before every call that changes something"
                           : strcmp(mode, "read-only") == 0 ? ": reads only, refuses every change"
                                                            : ": asks nothing";
        notice(a, DIM, "permission mode %s%s (/permissions MODE: allow, ask-edits, ask-all, read-only)", mode, what);
        return;
    }
    if (*norm) {
        m = cl_member("mode", norm);
        data = m ? cl_ask("set_permission_mode", m, err, sizeof err) : NULL;
        free(m);
    } else {
        data = cl_ask("get_permission_mode", NULL, err, sizeof err);
    }
    if (!data) {
        notice(a, RED, "permissions: %s", err);
        return;
    }
    {
        char *mode = jget(a, data, "$.permissionMode"), *allowed = jget(a, data, "$.allowed");
        const char *what = !mode                            ? ""
                           : strcmp(mode, "ask-edits") == 0 ? ": asks before writes and edits"
                           : strcmp(mode, "ask-all") == 0   ? ": asks before every call that changes something"
                           : strcmp(mode, "read-only") == 0 ? ": reads only, refuses every change"
                                                            : ": asks nothing";
        int some = allowed && strcmp(allowed, "[]") != 0;
        (void)snprintf(a->perm, sizeof a->perm, "%s", mode ? mode : "");
        (void)snprintf(a->perm_conv, sizeof a->perm_conv, "%s", a->conversation);
        a->perm_next[0] = '\0';
        notice(a, DIM, "permission mode %s%s%s%s%s", mode ? mode : "allow", what, some ? "; allowed for this conversation: " : "",
               some ? allowed : "", *arg ? "" : " (/permissions MODE: allow, ask-edits, ask-all, read-only)");
        free(mode);
        free(allowed);
    }
    free(data);
}

/* /codemode [on|off]: switches the codemode tool for this session (PIC_CODEMODE for the requests
 * this terminal starts) and the open conversation (set_codemode). */
static void codemode_switch(app *a, const char *arg) {
    const char *env = getenv("PIC_CODEMODE");
    char err[256], *data;
    int on;
    if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
        on = strcmp(arg, "on") == 0;
    } else if (*arg) {
        notice(a, RED, "/codemode takes on or off, or nothing to switch it");
        return;
    } else if (env && *env) {
        on = !(strcmp(env, "on") == 0 || strcmp(env, "true") == 0);
    } else {
        char *set = cl_setting("codemode");
        on = !(set && strcmp(set, "true") == 0);
        free(set);
    }
    if (!(data = cl_ask("set_codemode", on ? "\"enabled\":true" : "\"enabled\":false", err, sizeof err))) {
        notice(a, RED, "codemode: %s", err);
        return;
    }
    free(data);
    notice(a, DIM, on ? "codemode on for this session: the model can run scripts that call the other tools"
                      : "codemode off for this session");
}

static void tool_start(app *a, const char *ev) {
    char *name, *id, title[1024];
    toolblk *grown, *b;
    if (nested_event(a, ev, 1)) {
        return;
    }
    name = jget(a, ev, "$.toolName");
    id = jget(a, ev, "$.toolCallId");
    grown = realloc(a->blocks, (size_t)(a->nblocks + 1) * sizeof *grown);
    if (grown) {
        a->blocks = grown;
        b = &a->blocks[a->nblocks++];
        memset(b, 0, sizeof *b);
        (void)snprintf(b->name, sizeof b->name, "%s", name ? name : "tool");
        (void)snprintf(b->id, sizeof b->id, "%s", id ? id : "");
        tool_title(a, ev, b->name, title, sizeof title);
        b->title = strdup(title);
        b->diff = strcmp(b->name, "edit") == 0 ? edit_diff(a, ev) : NULL;
        b->content = strcmp(b->name, "write") == 0      ? jget(a, ev, "$.args.content")
                     : strcmp(b->name, "codemode") == 0 ? jget(a, ev, "$.args.script")
                                                        : NULL;
        b->start_ms = now_ms();
    }
    free(name);
    free(id);
}

/* Formats compact structured summaries for agent* tool cards while keeping full raw output in
 * b->output for ctrl+o expansion. All untrusted fields are sanitized before rendering. */
static void agent_tool_summarize(app *a, toolblk *b) {
    char buf[512];
    if (!b || b->state != TUI_TOOL_OK || !b->output || !*b->output) {
        return;
    }
    if (strcmp(b->name, "agent_inspect") == 0) {
        if (b->output[0] == '{') {
            char *sid = jget(a, b->output, "$.id"), *st = jget(a, b->output, "$.state"),
                 *prev = jget(a, b->output, "$.outputPreview"), *ptitle = jget(a, b->output, "$.pendingPermission.title"),
                 *atool = jget(a, b->output, "$.activeTool");
            char c_sid[80], c_st[32], c_prev[256], c_ptitle[256], c_atool[256];
            long long tc = jnum(a, b->output, "$.toolCount");
            long long tb = jnum(a, b->output, "$.totalBytes");
            if (tb <= 0) {
                tb = jnum(a, b->output, "$.outputLen");
            }
            ag_sanitize_1line(sid ? sid : "", c_sid, sizeof c_sid, 64);
            ag_sanitize_1line(st ? st : "", c_st, sizeof c_st, 24);
            ag_sanitize_1line(ptitle ? ptitle : "", c_ptitle, sizeof c_ptitle, 160);
            ag_sanitize_1line(atool ? atool : "", c_atool, sizeof c_atool, 160);
            ag_sanitize_1line(prev ? prev : "", c_prev, sizeof c_prev, 180);
            if (c_sid[0]) {
                char sz[24] = "", tools[32] = "";
                if (tc > 0) {
                    (void)snprintf(tools, sizeof tools, " \xc2\xb7 %lld tool%s", tc, tc == 1 ? "" : "s");
                }
                if (tb > 0) {
                    char sb[24];
                    tui_fmt_size((size_t)tb, sb, sizeof sb);
                    (void)snprintf(sz, sizeof sz, " \xc2\xb7 %s", sb);
                }
                (void)snprintf(buf, sizeof buf, "%s \xc2\xb7 %s%s%s", c_sid, c_st[0] ? c_st : "ok", tools, sz);
                free(b->title);
                b->title = strdup(buf);
            }
            free(b->calls);
            b->calls = NULL;
            if (c_ptitle[0]) {
                (void)snprintf(buf, sizeof buf, "Permission needed: %s", c_ptitle);
                b->calls = strdup(buf);
            } else if (c_atool[0]) {
                (void)snprintf(buf, sizeof buf, "Active: %s", c_atool);
                b->calls = strdup(buf);
            } else if (c_prev[0]) {
                b->calls = strdup(c_prev);
            }
            free(sid);
            free(st);
            free(prev);
            free(ptitle);
            free(atool);
        } else if (b->output[0] == '[') {
            char *summary = jsql(
                a,
                "SELECT count(*) || ' subagent' || CASE WHEN count(*) = 1 THEN '' ELSE 's' END ||"
                " CASE WHEN sum(CASE WHEN json_extract(value,'$.state')='running' THEN 1 ELSE 0 END) > 0"
                " THEN ' \xc2\xb7 ' || sum(CASE WHEN json_extract(value,'$.state')='running' THEN 1 ELSE 0 END) || ' running' ELSE '' END ||"
                " CASE WHEN sum(CASE WHEN json_extract(value,'$.state')='requires_action' THEN 1 ELSE 0 END) > 0"
                " THEN ' \xc2\xb7 ' || sum(CASE WHEN json_extract(value,'$.state')='requires_action' THEN 1 ELSE 0 END) || ' perm' ELSE '' END"
                " FROM json_each(?1)",
                b->output);
            char *ids = jsql(a, "SELECT group_concat(json_extract(value,'$.id') || ' (' || coalesce(json_extract(value,'$.state'),'') || ')', ', ') FROM json_each(?1)",
                             b->output);
            if (summary && *summary) {
                char c_sum[256];
                ag_sanitize_1line(summary, c_sum, sizeof c_sum, 120);
                free(b->title);
                b->title = strdup(c_sum);
            }
            free(b->calls);
            b->calls = NULL;
            if (ids && *ids) {
                char c_ids[384];
                ag_sanitize_1line(ids, c_ids, sizeof c_ids, 200);
                if (c_ids[0]) {
                    b->calls = strdup(c_ids);
                }
            }
            free(summary);
            free(ids);
        }
    } else if (strcmp(b->name, "agent") == 0) {
        if (strncmp(b->output, "Started ", 8) == 0) {
            const char *p = b->output + 8;
            const char *lp = strchr(p, '(');
            size_t len = lp ? (size_t)(lp - p) : strcspn(p, "\n.");
            while (len > 0 && p[len - 1] == ' ') {
                len--;
            }
            if (len > 0) {
                char raw_head[256], c_head[256], raw_m[32] = "", c_m[32] = "";
                const char *mode = strstr(b->output, "mode=");
                if (len >= sizeof raw_head) {
                    len = sizeof raw_head - 1;
                }
                memcpy(raw_head, p, len);
                raw_head[len] = '\0';
                ag_sanitize_1line(raw_head, c_head, sizeof c_head, 120);
                if (mode) {
                    size_t ml = strcspn(mode + 5, ",) \n");
                    if (ml >= sizeof raw_m) {
                        ml = sizeof raw_m - 1;
                    }
                    memcpy(raw_m, mode + 5, ml);
                    raw_m[ml] = '\0';
                    ag_sanitize_1line(raw_m, c_m, sizeof c_m, 24);
                }
                (void)snprintf(buf, sizeof buf, "%s%s%s", c_head, c_m[0] ? " \xc2\xb7 " : "", c_m);
                free(b->title);
                b->title = strdup(buf);
            }
            free(b->calls);
            b->calls = NULL;
        } else if (b->output[0] == '[') {
            const char *rb = strchr(b->output, ']');
            if (rb) {
                size_t hlen = (size_t)(rb - b->output - 1);
                if (hlen > 0) {
                    char raw_h[256], c_h[256];
                    if (hlen >= sizeof raw_h) {
                        hlen = sizeof raw_h - 1;
                    }
                    memcpy(raw_h, b->output + 1, hlen);
                    raw_h[hlen] = '\0';
                    ag_sanitize_1line(raw_h, c_h, sizeof c_h, 120);
                    if (c_h[0]) {
                        free(b->title);
                        b->title = strdup(c_h);
                    }
                }
                const char *body = rb + 1;
                while (*body == '\n' || *body == ' ') {
                    body++;
                }
                free(b->calls);
                b->calls = *body ? ag_sanitize_ml_alloc(body) : NULL;
            }
        }
    } else if (strcmp(b->name, "agent_steer") == 0) {
        if (strncmp(b->output, "Queued message for ", 19) == 0) {
            const char *p = b->output + 19;
            size_t len = strcspn(p, " (.\n");
            char raw_id[128], c_id[128];
            if (len >= sizeof raw_id) {
                len = sizeof raw_id - 1;
            }
            memcpy(raw_id, p, len);
            raw_id[len] = '\0';
            ag_sanitize_1line(raw_id, c_id, sizeof c_id, 64);
            (void)snprintf(buf, sizeof buf, "queued -> %s", c_id);
            free(b->title);
            b->title = strdup(buf);
            free(b->calls);
            b->calls = NULL;
        } else if (strncmp(b->output, "Steered ", 8) == 0) {
            const char *p = b->output + 8;
            size_t len = strcspn(p, " (.\n");
            char raw_id[128], c_id[128];
            if (len >= sizeof raw_id) {
                len = sizeof raw_id - 1;
            }
            memcpy(raw_id, p, len);
            raw_id[len] = '\0';
            ag_sanitize_1line(raw_id, c_id, sizeof c_id, 64);
            (void)snprintf(buf, sizeof buf, "steered -> %s", c_id);
            free(b->title);
            b->title = strdup(buf);
            free(b->calls);
            b->calls = NULL;
        } else if (b->output[0] == '[') {
            const char *rb = strchr(b->output, ']');
            if (rb) {
                size_t hlen = (size_t)(rb - b->output - 1);
                char raw_h[256], c_h[256];
                if (hlen >= sizeof raw_h) {
                    hlen = sizeof raw_h - 1;
                }
                memcpy(raw_h, b->output + 1, hlen);
                raw_h[hlen] = '\0';
                ag_sanitize_1line(raw_h, c_h, sizeof c_h, 120);
                if (c_h[0]) {
                    free(b->title);
                    b->title = strdup(c_h);
                }
                const char *body = rb + 1;
                while (*body == '\n' || *body == ' ') {
                    body++;
                }
                free(b->calls);
                b->calls = *body ? ag_sanitize_ml_alloc(body) : NULL;
            }
        }
    } else if (strcmp(b->name, "agent_stop") == 0) {
        if (strncmp(b->output, "Subagent ", 9) == 0) {
            const char *p = b->output + 9;
            size_t len = strcspn(p, " \n");
            int is_cancel = strstr(p, "cancelled") != NULL;
            char raw_id[128], c_id[128];
            if (len >= sizeof raw_id) {
                len = sizeof raw_id - 1;
            }
            memcpy(raw_id, p, len);
            raw_id[len] = '\0';
            ag_sanitize_1line(raw_id, c_id, sizeof c_id, 64);
            (void)snprintf(buf, sizeof buf, "%s -> %s", is_cancel ? "cancelled" : "terminated", c_id);
            free(b->title);
            b->title = strdup(buf);
            free(b->calls);
            b->calls = NULL;
        }
    } else if (strcmp(b->name, "agent_permission") == 0) {
        const char *q1 = strchr(b->output, '\'');
        const char *q2 = q1 ? strchr(q1 + 1, '\'') : NULL;
        const char *to = q2 ? strstr(q2 + 1, " to ") : NULL;
        if (q1 && q2 && to) {
            const char *id = to + 4;
            size_t dlen = (size_t)(q2 - q1 - 1), idlen = strcspn(id, ".\n ");
            char raw_d[64], c_d[64], raw_id[128], c_id[128];
            if (dlen >= sizeof raw_d) {
                dlen = sizeof raw_d - 1;
            }
            if (idlen >= sizeof raw_id) {
                idlen = sizeof raw_id - 1;
            }
            memcpy(raw_d, q1 + 1, dlen);
            raw_d[dlen] = '\0';
            memcpy(raw_id, id, idlen);
            raw_id[idlen] = '\0';
            ag_sanitize_1line(raw_d, c_d, sizeof c_d, 24);
            ag_sanitize_1line(raw_id, c_id, sizeof c_id, 64);
            (void)snprintf(buf, sizeof buf, "%s -> %s", c_d, c_id);
            free(b->title);
            b->title = strdup(buf);
            free(b->calls);
            b->calls = NULL;
        }
    }
}

static void tool_end(app *a, const char *ev) {
    char *id, *result;
    toolblk *b = NULL;
    if (nested_event(a, ev, 0)) {
        return;
    }
    id = jget(a, ev, "$.toolCallId");
    result = jget(a, ev, "$.result.content[0].text");
    for (int i = 0; i < a->nblocks; i++) {
        if (a->blocks[i].state == TUI_TOOL_PENDING && (!id || !a->blocks[i].id[0] || strcmp(a->blocks[i].id, id) == 0)) {
            b = &a->blocks[i];
            break;
        }
    }
    if (b) {
        b->state = jnum(a, ev, "$.isError") ? TUI_TOOL_ERROR : TUI_TOOL_OK;
        b->took_ms = now_ms() - b->start_ms;
        free(b->output); /* the live tail */
        b->output = result ? result : strdup("");
        result = NULL;
        agent_tool_summarize(a, b);
        tool_extract_images(a, b, ev, "$.result.content");
    }
    free(id);
    free(result);
}

static void qfree(char **q, int *n) {
    for (int i = 0; i < *n; i++) {
        free(q[i]);
    }
    *n = 0;
}

/* The strings of an array at PATH ("$.steering") into q. */
static void qload(app *a, const char *ev, const char *path, char **q, int *n) {
    qfree(q, n);
    for (int i = 0; i < MAX_QUEUED; i++) {
        char key[48], *t;
        (void)snprintf(key, sizeof key, "%s[%d]", path, i);
        if (!(t = jget(a, ev, key))) {
            break;
        }
        q[(*n)++] = t;
    }
}

/* Everything the child still holds (its queue, and what was sent and not yet
 * answered) back to the editor, with a note: the request ended without
 * running it. Pi puts queued messages back in the editor the same way. */
static void restore_held(app *a, int announce) {
    char *all[3 * MAX_QUEUED];
    int n = 0;
    for (int i = 0; i < a->nsteer && n < 3 * MAX_QUEUED; i++) {
        all[n++] = a->steer_q[i];
    }
    for (int i = 0; i < a->nfollow && n < 3 * MAX_QUEUED; i++) {
        all[n++] = a->follow_q[i];
    }
    for (int i = 0; i < a->nsent && n < 3 * MAX_QUEUED; i++) {
        all[n++] = a->sent_q[i];
    }
    if (n) {
        restore_texts(a, all, n);
        if (announce) {
            notice(a, DIM, "Restored %d queued message%s to editor", n, n > 1 ? "s" : "");
        }
    }
    qfree(a->steer_q, &a->nsteer);
    qfree(a->follow_q, &a->nfollow);
    qfree(a->sent_q, &a->nsent);
}

static const char *rc_origin_name(app *a, const char *origin);

/* The title pic gives the conversation (pic sessions), for the footer and the editor's border, in
 * place of the one guessed from its first prompt. Only between requests: pic sessions settles work
 * no process holds yet. */
static void load_title(app *a) {
    const char *args[] = {"sessions", "--json", NULL};
    char *out = NULL;
    a->title_guess = 0;
    if (!a->conversation[0] || a->name[0] || run_sync(a, args, &out) != 0) {
        free(out);
        return;
    }
    for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
        char *id, *title;
        nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        id = jget(a, line, "$.id");
        title = id && strcmp(id, a->conversation) == 0 ? jget(a, line, "$.title") : NULL;
        if (title) {
            (void)snprintf(a->conv_title, sizeof a->conv_title, "%s", title);
        }
        free(id);
        free(title);
    }
    free(out);
}

/* Text onto the prompt history, unless it is an API key: Up must never bring one back. */
static void history_keep(app *a, const char *text) {
    if (!pic_cred_keyshaped(text)) {
        tui_editor_history_add(a->ed, text);
    }
}

/* A new conversation's Up and Ctrl+R start with what was typed in this folder before. */
static void history_seed(app *a) {
    const char *args[] = {"sessions", "prompts", "--json", NULL};
    char *out = NULL;
    if (run_sync(a, args, &out) == 0) {
        for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
            char *t;
            nl = strchr(line, '\n');
            if (nl) {
                *nl = '\0';
            }
            t = jget(a, line, "$.text");
            if (t && *t) {
                history_keep(a, t);
            }
            free(t);
        }
    }
    free(out);
}

/* Ctrl+C and Esc Esc empty the editor; what was typed stays one Up away (Claude Code's). */
static void clear_draft(app *a) {
    const char *t = tui_editor_text(a->ed);
    if (t[strspn(t, " \t\n")]) {
        history_keep(a, t);
    }
    tui_editor_clear(a->ed);
}

static void on_event(app *a, const char *ev) {
    char *type = jget(a, ev, "$.type");
    if (!type) {
        return;
    }
    if (strcmp(type, "agent_start") == 0) {
        char *conv = jget(a, ev, "$.conversation"), *model = jget(a, ev, "$.model");
        if (conv) {
            (void)snprintf(a->conversation, sizeof a->conversation, "%s", conv);
        }
        if (model && *model) {
            (void)snprintf(a->model, sizeof a->model, "%s", model);
        }
        a->window = jnum(a, ev, "$.contextWindow");
        a->finishing = 0;
        free(conv);
        free(model);
    } else if (strcmp(type, "message_update") == 0) {
        char *kind = jget(a, ev, "$.assistantMessageEvent.type"), *delta = jget(a, ev, "$.assistantMessageEvent.delta");
        if (kind && delta && (strcmp(kind, "text_delta") == 0 || strcmp(kind, "thinking_delta") == 0)) {
            blocks_flush(a, 0); /* the reply goes below the tool calls before it */
            a->retry_n = 0;
            if (strcmp(kind, "text_delta") == 0 && a->thinking.len) {
                commit_thinking(a); /* the thinking is over: it goes above the text it precedes */
            }
            /* Thinking is always kept; whether it is shown is decided when it is committed. */
            (void)text_add(strcmp(kind, "text_delta") == 0 ? &a->stream : &a->thinking, delta, strlen(delta));
        }
        free(kind);
        free(delta);
    } else if (strcmp(type, "message_end") == 0) {
        char *role = jget(a, ev, "$.message.role"), *stop = jget(a, ev, "$.message.stopReason");
        if (role && strcmp(role, "assistant") == 0) {
            if (stop && strcmp(stop, "aborted") == 0) {
                /* Pi's abort: what streamed stays on screen (agent_end commits it);
                 * it is not in the context, and nothing is asked again. */
            } else if (stop && strcmp(stop, "error") == 0) {
                char *err = jget(a, ev, "$.message.errorMessage");
                /* The partial reply is dropped. A long one may have had finished
                 * lines committed already; say so rather than leave them
                 * unexplained (auto_retry_start says whether it is asked again). */
                if (a->stream_off > 0) {
                    notice(a, YELLOW, "(the reply above was cut off)");
                }
                text_clear(&a->stream);
                text_clear(&a->thinking);
                a->stream_off = 0;
                a->stream_fence = 0;
                (void)snprintf(a->status, sizeof a->status, "reply failed: %s", err ? err : "error");
                free(err);
            } else {
                long long in = jnum(a, ev, "$.message.usage.input"), out = jnum(a, ev, "$.message.usage.output"),
                          cr = jnum(a, ev, "$.message.usage.cacheRead"), cw = jnum(a, ev, "$.message.usage.cacheWrite");
                char *cost = jget(a, ev, "$.message.usage.cost.total");
                if (cost) { /* priced models only: nothing shows when absent */
                    a->cost += strtod(cost, NULL);
                    free(cost);
                }
                a->in += in;
                a->out += out;
                a->cache_read += cr;
                a->cache_write += cw;
                if (in + cr + cw + out > 0) {
                    a->context = in + cr + cw + out;
                }
                if (!a->stream.len && a->ext_running) { /* followed, not streamed: the text is the message's */
                    for (int i = 0;; i++) {
                        char path[64], *bt, *tx;
                        (void)snprintf(path, sizeof path, "$.message.content[%d].type", i);
                        if (!(bt = jget(a, ev, path))) {
                            break;
                        }
                        (void)snprintf(path, sizeof path, "$.message.content[%d].text", i);
                        if (strcmp(bt, "text") == 0 && (tx = jget(a, ev, path)) != NULL) {
                            (void)text_add(&a->stream, tx, strlen(tx));
                            free(tx);
                        }
                        free(bt);
                    }
                    if (a->stream.len) {
                        blocks_flush(a, 0); /* no deltas came to put it there: the reply goes below its tool calls */
                    }
                }
                commit_stream(a);
                a->status[0] = '\0';
                a->retry_n = 0;
                a->finishing = stop && strcmp(stop, "toolUse") != 0 && a->nsteer == 0 && a->nfollow == 0;
                if (stop && (strcmp(stop, "length") == 0 || strcmp(stop, "max_tokens") == 0)) {
                    notice(a, RED, "Response was truncated before completion.");
                }
            }
        }
        free(role);
        free(stop);
    } else if (strcmp(type, "auto_retry_start") == 0) {
        a->retry_n = (int)jnum(a, ev, "$.attempt");
        a->retry_max = (int)jnum(a, ev, "$.maxAttempts");
        a->retry_delay = (long)jnum(a, ev, "$.delayMs");
        a->retry_at = now_ms();
        a->retried = a->retry_n;
        a->status[0] = '\0'; /* draw shows the live countdown instead */
    } else if (strcmp(type, "queue_update") == 0) {
        qload(a, ev, "$.steering", a->steer_q, &a->nsteer);
        qload(a, ev, "$.followUp", a->follow_q, &a->nfollow);
        /* What the child lists is journaled: nothing of ours is in flight any more. */
        qfree(a->sent_q, &a->nsent);
    } else if (strcmp(type, "subagent_update") == 0) {
        ag_on_update(a, ev);
    } else if (strcmp(type, "queue_returned") == 0) {
        /* The request ended without running what it still held. */
        qload(a, ev, "$.steering", a->steer_q, &a->nsteer);
        qload(a, ev, "$.followUp", a->follow_q, &a->nfollow);
        restore_held(a, 1);
    } else if (strcmp(type, "message_start") == 0) {
        char *role = jget(a, ev, "$.message.role");
        if (role && strcmp(role, "user") == 0) {
            if (a->skip_user) { /* the request's own text, shown when it was sent */
                a->skip_user = 0;
                commit_json_images(a, ev, "$.message.content", NULL, a->skip_user_imgs);
                a->skip_user_imgs = 0;
            } else { /* steering or a follow-up, delivered where it lands in the reply */
                char *t = jget(a, ev, "$.message.content[0].text"), *origin = jget(a, ev, "$.origin");
                if (t && a->ext_running && a->ext_sent[0] && strcmp(a->ext_sent[0], t) == 0) {
                    free(a->ext_sent[0]); /* typed here and shown when sent */
                    memmove(a->ext_sent, a->ext_sent + 1, sizeof a->ext_sent - sizeof a->ext_sent[0]);
                    a->ext_sent[7] = NULL;
                } else if (t) {
                    blocks_flush(a, 0);
                    commit_stream(a);
                    if (origin && strncmp(origin, "remote:", 7) == 0) {
                        const char *name = rc_origin_name(a, origin);
                        size_t fn = strlen(name) + strlen(t) + 8;
                        char *from = malloc(fn);
                        if (from) {
                            (void)snprintf(from, fn, "from %s: %s", name, t);
                            commit_user(a, from);
                        }
                        free(from);
                    } else {
                        commit_user(a, t);
                    }
                    commit_json_images(a, ev, "$.message.content", NULL, 0);
                }
                free(t);
                free(origin);
            }
        }
        free(role);
    } else if (strcmp(type, "response") == 0) {
        char *cmd = jget(a, ev, "$.command");
        int ok = jnum(a, ev, "$.success") == 1;
        if (cmd && (strcmp(cmd, "steer") == 0 || strcmp(cmd, "follow_up") == 0)) {
            if (a->nsent > 0) { /* answered in order: journaled, or refused */
                if (!ok) {
                    char *err = jget(a, ev, "$.error");
                    notice(a, RED, "%s", err ? err : "the message was not queued");
                    free(err);
                    restore_texts(a, a->sent_q, 1);
                }
                free(a->sent_q[0]);
                memmove(a->sent_q, a->sent_q + 1, (size_t)(a->nsent - 1) * sizeof *a->sent_q);
                a->nsent--;
            }
        } else if (cmd && strcmp(cmd, "clear_queue") == 0) {
            char *got[2 * MAX_QUEUED + MAX_QUEUED];
            int n = 0;
            a->clear_sent = 0;
            for (int i = 0; ok && i < MAX_QUEUED; i++) {
                char key[48];
                (void)snprintf(key, sizeof key, "$.data.steering[%d]", i);
                if (!(got[n] = jget(a, ev, key))) {
                    break;
                }
                n++;
            }
            for (int i = 0; ok && i < MAX_QUEUED; i++) {
                char key[48];
                (void)snprintf(key, sizeof key, "$.data.followUp[%d]", i);
                if (!(got[n] = jget(a, ev, key))) {
                    break;
                }
                n++;
            }
            for (int i = 0; i < a->nqueue && n < 3 * MAX_QUEUED; i++) {
                got[n++] = a->queue[i];
            }
            if (n) {
                restore_texts(a, got, n);
            }
            if (a->clear_notice) {
                if (n) {
                    notice(a, DIM, "Restored %d queued message%s to editor", n, n > 1 ? "s" : "");
                } else {
                    notice(a, DIM, "No queued messages to restore");
                }
            }
            for (int i = 0; i < n - a->nqueue; i++) {
                free(got[i]);
            }
            for (int i = 0; i < a->nqueue; i++) {
                free(a->queue[i]);
            }
            a->nqueue = 0;
            qfree(a->steer_q, &a->nsteer);
            qfree(a->follow_q, &a->nfollow);
            qfree(a->sent_q, &a->nsent);
            a->clear_notice = 0;
        }
        free(cmd);
    } else if (strcmp(type, "tool_execution_update") == 0) {
        char *id = jget(a, ev, "$.toolCallId"), *part = jget(a, ev, "$.partialResult.content[0].text"),
             *parent = jget(a, ev, "$.parentToolCallId");
        if (parent) { /* a script's call: its row is a line of the script's */
            free(part);
            part = NULL;
        }
        free(parent);
        for (int i = 0; part && i < a->nblocks; i++) {
            if (a->blocks[i].state == TUI_TOOL_PENDING && (!id || !a->blocks[i].id[0] || strcmp(a->blocks[i].id, id) == 0)) {
                free(a->blocks[i].output);
                a->blocks[i].output = part;
                part = NULL;
                break;
            }
        }
        free(id);
        free(part);
    } else if (strcmp(type, "tool_execution_start") == 0) {
        a->finishing = 0;
        commit_stream(a);
        tool_start(a, ev);
    } else if (strcmp(type, "tool_execution_end") == 0) {
        tool_end(a, ev);
    } else if (strcmp(type, "compaction_start") == 0) {
        (void)snprintf(a->status, sizeof a->status, "Compacting the conversation\xe2\x80\xa6");
    } else if (strcmp(type, "compaction_end") == 0) {
        char *err = jget(a, ev, "$.errorMessage");
        if (a->compacting) {
            a->seen_end = 1; /* /compact's result is this */
        }
        if (err && strcmp(err, "Compaction cancelled") == 0) {
            notice(a, RED, "%s", err);
        } else if (err) {
            notice(a, RED, "compaction failed: %s", err);
        } else {
            notice(a, DIM, "\xe2\x94\x80 compacted %lld tokens of history into a summary \xe2\x94\x80",
                   jnum(a, ev, "$.result.tokensBefore"));
        }
        a->status[0] = '\0';
        free(err);
    } else if (strcmp(type, "key_failure") == 0) { /* a pic event: the swap prompt follows the child's end */
        char *req = jget(a, ev, "$.request"), *prov = jget(a, ev, "$.provider"), *label = jget(a, ev, "$.label"),
             *state = jget(a, ev, "$.state");
        memset(&a->kp, 0, sizeof a->kp);
        a->kp.pending = 1;
        (void)snprintf(a->kp.request, sizeof a->kp.request, "%s", req ? req : "");
        (void)snprintf(a->kp.provider, sizeof a->kp.provider, "%s", prov ? prov : "");
        (void)snprintf(a->kp.label, sizeof a->kp.label, "%s", label ? label : "");
        a->kp.state = !state                        ? PIC_KEY_OTHER
                      : strcmp(state, "invalid") == 0 ? PIC_KEY_INVALID
                      : strcmp(state, "credit") == 0  ? PIC_KEY_CREDIT
                      : strcmp(state, "limited") == 0 ? PIC_KEY_LIMITED
                                                      : PIC_KEY_OTHER;
        a->kp.status = (int)jnum(a, ev, "$.status");
        a->kp.until = jnum(a, ev, "$.until");
        a->status[0] = '\0';
        a->key_seg_at = 0; /* the footer reads the new state */
        free(req);
        free(prov);
        free(label);
        free(state);
    } else if (strcmp(type, "agent_end") == 0) {
        char *status = jget(a, ev, "$.status"), *err = jget(a, ev, "$.errorMessage");
        if (a->title_guess) {
            load_title(a);
        }
        blocks_flush(a, 1);
        commit_stream(a);
        a->seen_end = 1;
        /* the user cancelled: they are here, nothing to signal */
        a->done_kind = status && strcmp(status, "failed") == 0 ? (err && strcmp(err, "cancelled") == 0 ? 0 : 2) : 1;
        if (a->kp.pending) {
            a->done_kind = 2; /* waits on the user's choice of key */
        }
        if (status && strcmp(status, "failed") == 0) {
            if (err && strcmp(err, "cancelled") == 0) {
                notice(a, RED, "Operation aborted. Your prompt is one Up away."); /* Pi's words, and where the prompt went */
            } else if (a->retried > 0) {
                notice(a, RED, "Retry failed after %d attempts: %s", a->retried, err ? err : "Unknown error");
            } else {
                notice(a, RED, "request failed: %s", err ? err : "");
            }
        } else if (status && strcmp(status, "stopped") == 0) {
            char *why = jget(a, ev, "$.stopReason");
            notice(a, YELLOW, "request stopped (%s); send a message to continue", why ? why : "");
            free(why);
        } else {
            /* The workspace's verify command, when it has one: one quiet line. */
            char *verdict = jget(a, ev, "$.verdict");
            if (verdict) {
                int pass = strcmp(verdict, "pass") == 0, fail = strcmp(verdict, "fail") == 0;
                notice(a, pass ? DIM : YELLOW, "verify: %s", pass ? "passed" : fail ? "failed" : "unknown (not run again)");
            }
            free(verdict);
        }
        a->status[0] = '\0';
        a->retry_n = 0;
        (void)tui_git_branch(a->o->workspace, a->branch, sizeof a->branch); /* the agent may have switched it */
        free(status);
        free(err);
    }
    free(type);
}

static void app_command(app *a, char *line);
static void done_signal(app *a);
static void done_signal_for(app *a, long started_ms, const char *what);

/* Queued commands, then the next message, once nothing holds the journal. */
static void run_queued(app *a) {
    while (a->nqueue && !a->working && !a->bash.running && !a->quit && !a->unfinished[0]) {
        char *next = a->queue[0];
        memmove(a->queue, a->queue + 1, (size_t)(a->nqueue - 1) * sizeof *a->queue);
        a->nqueue--;
        if (run_bang(a, next)) {
            /* a command: started above */
        } else if (next[0] == '/' && !template_for(a, next) && !skill_for(a, next) &&
                   (a->skill_commands || strncmp(next, "/skill:", 7) != 0)) {
            app_command(a, next);
        } else {
            start_request(a, next, NULL, 0);
        }
        free(next);
    }
}

/* Handles complete event lines; at the end of the child, settles the run. */
static void app_pump(app *a) {
    int done = drain(&a->run);
    char *s = a->run.outbuf.buf;
    size_t used = 0;
    while (s && used < a->run.outbuf.len) {
        char *nl = memchr(s + used, '\n', a->run.outbuf.len - used);
        if (!nl) {
            break;
        }
        *nl = '\0';
        on_event(a, s + used);
        used = (size_t)(nl - s) + 1;
    }
    if (used) {
        memmove(s, s + used, a->run.outbuf.len - used);
        a->run.outbuf.len -= used;
        s[a->run.outbuf.len] = '\0';
    }
    /* Settled when the child has exited (not at end of output: a command it
     * started in the background may hold the pipes open). Then read what is
     * left and stop listening. */
    {
        int status = 0;
        pid_t w = waitpid(a->run.pid, &status, WNOHANG);
        (void)done;
        if (w != a->run.pid) {
            if (a->stop_at && now_ms() - a->stop_at > STOP_GRACE_MS * a->stop_level && a->stop_level < 3) {
                /* Not stopping on SIGINT: SIGTERM, then SIGKILL (the journal recovers). */
                a->stop_level++;
                (void)kill(a->run.pid, a->stop_level == 2 ? SIGTERM : SIGKILL);
            }
            return;
        }
        run_ended(&a->run, status);
        (void)drain(&a->run);
        if (a->run.outbuf.len) {
            (void)text_add(&a->run.outbuf, "\n", 1);
            for (char *line = a->run.outbuf.buf, *nl; line && *line; line = nl + 1) {
                nl = strchr(line, '\n');
                *nl = '\0';
                on_event(a, line);
            }
        }
        if (a->run.out >= 0) {
            close(a->run.out);
        }
        if (a->run.err >= 0) {
            close(a->run.err);
        }
        if (a->run.in >= 0) {
            close(a->run.in);
        }
        child_pid = 0;
        a->abort_sent = a->clear_sent = a->clear_notice = 0;
        a->stop_at = 0;
        a->stop_level = 0;
        commit_stream(a);
        if (a->compacting) { /* Pi's showError: "Nothing to compact (session too small)", "Already compacted" */
            const char *e = a->run.errbuf.buf ? a->run.errbuf.buf : "";
            size_t n = strlen(e);
            while (n && (e[n - 1] == '\n' || e[n - 1] == '\r')) {
                n--;
            }
            if (!a->seen_end && WIFEXITED(status) && WEXITSTATUS(status) != 0 && n) {
                notice(a, RED, "%.*s", (int)(strncmp(e, "pic: ", 5) == 0 ? n - 5 : n), strncmp(e, "pic: ", 5) == 0 ? e + 5 : e);
            }
            a->seen_end = 1;
            a->compacting = 0;
        }
        if (a->kp.pending) { /* refused for its key: the request waits on the swap prompt */
            a->resuming = 0;
            a->seen_end = 1;
            kp_show(a);
        }
        if (a->resuming) { /* ended: done with it; else the offer stands (no key here, say) */
            int ended = a->seen_end;
            a->resuming = 0;
            if (ended) {
                a->unfinished[0] = '\0';
            } else {
                if (a->run.errbuf.len) {
                    notice(a, RED, "%s", a->run.errbuf.buf);
                }
                notice(a, YELLOW, "the last request was interrupted: Enter to resume, Esc to drop it");
                a->seen_end = 1;
            }
        }
        if (!a->seen_end && ((WIFEXITED(status) && WEXITSTATUS(status) != 0) || WIFSIGNALED(status)) && find_unfinished(a)) {
            if (a->run.errbuf.len && !strstr(a->run.errbuf.buf, "still working on a request (pic run finishes it)")) {
                notice(a, RED, "%s", a->run.errbuf.buf);
            }
            notice(a, YELLOW, "the last request was interrupted: Enter to resume, Esc to drop it");
            a->seen_end = 1;
        }
        if (!a->seen_end) {
            if (a->run.errbuf.len) {
                notice(a, RED, "%s", a->run.errbuf.buf);
            }
            if (WIFSIGNALED(status)) {
                notice(a, RED, "the request stopped (signal %d)", WTERMSIG(status));
                a->done_kind = 2;
            } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
                notice(a, RED, "the request failed (exit %d)", WEXITSTATUS(status));
                a->done_kind = 2;
            }
        }
        free(a->run.outbuf.buf);
        free(a->run.errbuf.buf);
        memset(&a->run, 0, sizeof a->run);
        a->run.in = a->run.out = a->run.err = -1;
        a->working = 0;
        sync_progress(a);
        ag_fetch_counts(a);
        if (a->ag.on && !a->ag.steer_id[0]) {
            ag_build(a);
        }
        restore_held(a, 1); /* sent or queued, and never run: back to the editor */
        blocks_flush(a, 1);
        a->status[0] = '\0';
        run_queued(a);
        if (a->done_kind && !a->working && !a->bash.running) { /* nothing queued ran: pic waits for the user */
            term_status_set(a, a->done_kind == 2 ? "error" : "done", NULL,
                            a->done_kind == 2 ? "request failed" : "reply ready");
            done_signal(a);
        } else if (!a->working && !a->bash.running) {
            term_status_set(a, "idle", NULL, NULL);
        }
        a->done_kind = 0;
    }
}

/* ---- commands ---------------------------------------------------------- */

/* SQL over one JSON argument (?1) giving one text value, malloc'd; NULL when none. */
static char *jsql(app *a, const char *sql, const char *doc) {
    sqlite3_stmt *q = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(a->db, sql, -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, doc, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_type(q, 0) != SQLITE_NULL) {
            out = strdup((const char *)sqlite3_column_text(q, 0));
        }
    }
    sqlite3_finalize(q);
    return out;
}

/* A journaled reply drawn as it was live: its thinking, text and tool calls
 * in order (a call waits in a->blocks for its result). */
static void history_reply(app *a, const char *line) {
    for (int i = 0;; i++) {
        char key[48], *block, *type;
        (void)snprintf(key, sizeof key, "$.content[%d]", i);
        if (!(block = jget(a, line, key))) {
            break;
        }
        type = jget(a, block, "$.type");
        if (type && strcmp(type, "thinking") == 0) {
            char *t = jget(a, block, "$.thinking");
            blocks_flush(a, 1);
            text_clear(&a->thinking);
            (void)text_add(&a->thinking, t ? t : "", t ? strlen(t) : 0);
            commit_thinking(a);
            free(t);
        } else if (type && strcmp(type, "text") == 0) {
            char *t = jget(a, block, "$.text");
            blocks_flush(a, 1);
            if (t && t[strspn(t, " \t\r\n")]) {
                text_clear(&a->stream);
                (void)text_add(&a->stream, t, strlen(t));
                commit_stream(a);
            }
            free(t);
        } else if (type && strcmp(type, "toolCall") == 0) {
            char *ev = jsql(a, "SELECT json_object('toolName', json_extract(?1, '$.name'), 'toolCallId', json_extract(?1, '$.id'),"
                               " 'args', json(coalesce(json_extract(?1, '$.arguments'), '{}')))", block);
            if (ev) {
                tool_start(a, ev);
            }
            free(ev);
        }
        free(type);
        free(block);
    }
}

/* A journaled tool result completes its call's block, drawn when the calls
 * before it are. */
static void history_result(app *a, const char *line) {
    char *ev = jsql(a, "SELECT json_object('toolCallId', json_extract(?1, '$.callId'), 'isError', json_extract(?1, '$.isError'),"
                       " 'result', json_object('content', json_array(json_object('type', 'text', 'text', json_extract(?1, '$.text')))))",
                    line);
    int found = 0;
    for (int i = 0; ev && i < a->nblocks; i++) {
        found |= a->blocks[i].state == TUI_TOOL_PENDING;
    }
    if (!found) { /* a result whose call is not on the path: draw it on its own */
        char *tool = jget(a, line, "$.tool"), *callid = jget(a, line, "$.callId"), *start;
        start = jsql(a, "SELECT json_object('toolName', ?1)", tool ? tool : "tool");
        if (start) {
            tool_start(a, start);
            if (callid) {
                (void)snprintf(a->blocks[a->nblocks - 1].id, sizeof a->blocks[0].id, "%s", callid);
            }
        }
        free(start);
        free(tool);
        free(callid);
    }
    int target = -1;
    if (ev) {
        char *cid = jget(a, line, "$.callId");
        for (int i = 0; i < a->nblocks; i++) {
            if (a->blocks[i].state == TUI_TOOL_PENDING && (!cid || !a->blocks[i].id[0] || strcmp(a->blocks[i].id, cid) == 0)) {
                target = i;
                break;
            }
        }
        free(cid);
        tool_end(a, ev);
        if (target >= 0 && target < a->nblocks && jget_has(a, line, "$.images")) {
            tool_extract_images(a, &a->blocks[target], line, "$.images");
        }
    }
    for (int i = 0; i < a->nblocks; i++) {
        if (a->blocks[i].state != TUI_TOOL_PENDING) {
            a->blocks[i].took_ms = -1; /* not journaled: no "Took" */
        }
    }
    blocks_flush(a, 0);
    free(ev);
}

static void app_show_history(app *a) {
    const char *args[] = {"log", "--json", a->conversation, NULL};
    char *out = NULL;
    /* the footer counts the conversation's requests, as Pi's counts its session's */
    a->in = a->out = a->cache_read = a->cache_write = a->context = 0;
    a->cost = 0;
    if (run_sync(a, args, &out) == 0) {
        for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
            char *kind, *t;
            nl = strchr(line, '\n');
            if (nl) {
                *nl = '\0';
            }
            kind = jget(a, line, "$.kind");
            t = jget(a, line, "$.text");
            char *bash_cmd = kind && strcmp(kind, "user") == 0 ? jget(a, line, "$.bash.command") : NULL;
            if (!kind || strcmp(kind, "tool_result") != 0) {
                blocks_flush(a, 1);
            }
            if (jget_has(a, line, "$.usage")) {
                long long tin = jnum(a, line, "$.usage.pic_tokens.input"), tout = jnum(a, line, "$.usage.pic_tokens.output"),
                          tcr = jnum(a, line, "$.usage.pic_tokens.cacheRead"), tcw = jnum(a, line, "$.usage.pic_tokens.cacheWrite");
                char *cost = jget(a, line, "$.usage.pic_cost.total");
                a->in += tin;
                a->out += tout;
                a->cache_read += tcr;
                a->cache_write += tcw;
                if (tin + tout + tcr + tcw > 0) {
                    a->context = tin + tout + tcr + tcw;
                }
                a->cost += cost ? strtod(cost, NULL) : 0;
                free(cost);
            }
            if (bash_cmd) { /* a "!" command: drawn as it was when it ran */
                char *output = jget(a, line, "$.bash.output"), *code = jget(a, line, "$.bash.exitCode");
                int cancelled = jnum(a, line, "$.bash.cancelled") == 1;
                tui_bash b = {bash_cmd, output ? output : "", cancelled ? TUI_BASH_CANCELLED : TUI_BASH_DONE,
                              code ? atoi(code) : cancelled ? 0 : 1, jnum(a, line, "$.bash.excludeFromContext") == 1};
                commit_bash(a, &b);
                free(output);
                free(code);
            } else if (kind && strcmp(kind, "user") == 0) {
                char *origin = jget(a, line, "$.origin");
                if (origin && strncmp(origin, "remote:", 7) == 0 && t) { /* a phone's, as it showed live */
                    const char *name = rc_origin_name(a, origin);
                    size_t fn = strlen(name) + strlen(t) + 8;
                    char *from = malloc(fn);
                    if (from) {
                        (void)snprintf(from, fn, "from %s: %s", name, t);
                    }
                    commit_user(a, from ? from : t);
                    free(from);
                } else {
                    commit_user(a, t ? t : "");
                }
                if (jget_has(a, line, "$.images")) {
                    commit_json_images(a, line, "$.images", NULL, 0);
                }
                free(origin);
                if (t && *t) { /* Up/Down recalls the conversation's messages, oldest first */
                    history_keep(a, t);
                }
            } else if (kind && (strcmp(kind, "assistant") == 0 || strcmp(kind, "answer") == 0)) {
                if (jget_has(a, line, "$.content")) {
                    history_reply(a, line);
                } else if (t && *t) {
                    text_clear(&a->stream);
                    (void)text_add(&a->stream, t, strlen(t));
                    commit_stream(a);
                }
            } else if (kind && strcmp(kind, "tool_result") == 0) {
                history_result(a, line);
            } else if (kind && strcmp(kind, "compaction") == 0) {
                notice(a, DIM, "\xe2\x94\x80 compacted history \xe2\x94\x80");
            } else if (kind && strcmp(kind, "branch_summary") == 0) { /* Pi's BranchSummaryMessageComponent */
                tui_lines shut = {NULL, 0, 0}, open_ = {NULL, 0, 0}, l = {NULL, 0, 0};
                tui_md_opts o;
                size_t cols = transcript_cols(a);
                char hint[96];
                notice(a, BOLD, "[branch]");
                (void)snprintf(hint, sizeof hint, "Branch summary (%sctrl+o%s to expand)", DIM, RESET);
                (void)tui_lines_add(&shut, hint, strlen(hint));
                (void)tui_lines_add(&open_, BOLD "Branch Summary" RESET, strlen(BOLD "Branch Summary" RESET));
                (void)tui_lines_add(&open_, "", 0);
                md_opts(a, &o);
                (void)tui_markdown(t ? t : "", t ? strlen(t) : 0, cols, &o, &open_);
                (void)tui_lines_add(&l, "", 0);
                commit_lines(a, &l);
                (void)tui_transcript_expandable(a->tr, (const char *const *)shut.lines, shut.n, (const char *const *)open_.lines,
                                                open_.n);
                if (a->expand_tools) {
                    commit_drawn(a, &open_);
                } else {
                    commit_drawn(a, &shut);
                }
                tui_lines_clear(&shut);
                tui_lines_clear(&open_);
            }
            free(bash_cmd);
            free(kind);
            free(t);
        }
        blocks_flush(a, 1);
    }
    free(out);
}

static void pick_free(app *a) {
    for (int i = 0; i < a->npick; i++) {
        free(a->pick_ids[i]);
        free(a->pick_rows[i]);
    }
    free(a->pick_ids);
    free(a->pick_rows);
    free(a->pick_mark);
    free(a->pick_portal);
    for (int i = 0; a->pick_ws && i < a->npick; i++) {
        free(a->pick_ws[i]);
    }
    free(a->pick_ws);
    a->pick_ws = NULL;
    a->pick_ids = a->pick_rows = NULL;
    a->pick_mark = NULL;
    a->pick_portal = NULL;
    a->npick = a->pick_at = a->picking = a->pick_trash = a->pick_archived = 0;
}

static void pick_undo_free(app *a) {
    for (int i = 0; i < a->npick_undo; i++) {
        free(a->pick_undo[i]);
    }
    free(a->pick_undo);
    a->pick_undo = NULL;
    a->npick_undo = 0;
}

/* The picker closed: what d did can no longer be undone with u (/restore still can). */
static void pick_close(app *a) {
    pick_free(a);
    pick_undo_free(a);
    a->pick_msg[0] = '\0';
    a->pick_filter[0] = '\0';
    a->pick_filtering = a->pick_all = 0;
    free(a->pick_all_cache);
    a->pick_all_cache = NULL;
}

/* Pi's session selector shows forks under the conversation they came from
 * (session-selector.ts: flattenSessionTree, buildTreePrefix): siblings ordered by
 * their subtree's latest activity, "\xe2\x94\x9c\xe2\x94\x80 " / "\xe2\x94\x94\xe2\x94\x80 " branches, a "\xe2\x94\x82  " where an ancestor continues.
 * ids and rows arrive most recent first, parents[i] is row i's forkedFrom (or NULL);
 * both arrays are reordered in place and the prefixes put in front of the rows. */
typedef struct {
    int *first, *next, *key, *order, n, out;
    char **ids, **rows, **parents;
    char **nids, **nrows;
    unsigned char *portal, *nportal;
} pick_tree_ctx;

static void pick_walk(pick_tree_ctx *c, int node, int depth, const char *anc, int last) {
    char prefix[256] = "", row[1024];
    if (depth > 0 && strlen(anc) + 8 < sizeof prefix) {
        (void)snprintf(prefix, sizeof prefix, "%s%s", anc, last ? "\xe2\x94\x94\xe2\x94\x80 " : "\xe2\x94\x9c\xe2\x94\x80 ");
    }
    (void)snprintf(row, sizeof row, "%s%s", prefix, c->rows[node]);
    c->nids[c->out] = c->ids[node];
    if (c->nportal) {
        c->nportal[c->out] = c->portal ? c->portal[node] : 0;
    }
    c->nrows[c->out++] = strdup(row);
    for (int ch = c->first[node]; ch >= 0; ch = c->next[ch]) {
        char sub[256];
        /* an ancestor below the root that is not the last child lets its line run down */
        (void)snprintf(sub, sizeof sub, "%s%s", anc, depth > 0 && !last ? "\xe2\x94\x82  " : "   ");
        if (depth < 40) {
            pick_walk(c, ch, depth + 1, sub, c->next[ch] < 0);
        }
    }
}

static void pick_tree(app *a, char **parents) {
    int n = a->npick;
    pick_tree_ctx c = {0};
    int *par = n ? malloc((size_t)n * sizeof *par) : NULL, *tail = n ? malloc((size_t)n * sizeof *tail) : NULL;
    int *ord = n ? malloc((size_t)n * sizeof *ord) : NULL;
    int roots_first = -1, roots_tail = -1;
    c.n = n;
    c.first = n ? malloc((size_t)n * sizeof *c.first) : NULL;
    c.next = n ? malloc((size_t)n * sizeof *c.next) : NULL;
    c.key = n ? malloc((size_t)n * sizeof *c.key) : NULL;
    c.nids = n ? malloc((size_t)n * sizeof *c.nids) : NULL;
    c.nrows = n ? malloc((size_t)n * sizeof *c.nrows) : NULL;
    c.nportal = n && a->pick_portal ? malloc((size_t)n * sizeof *c.nportal) : NULL;
    c.ids = a->pick_ids;
    c.rows = a->pick_rows;
    c.portal = a->pick_portal;
    if (n && par && tail && ord && c.first && c.next && c.key && c.nids && c.nrows && (!a->pick_portal || c.nportal)) {
        for (int i = 0; i < n; i++) {
            par[i] = -1;
            for (int j = 0; j < n && parents[i]; j++) {
                par[i] = j != i && strcmp(a->pick_ids[j], parents[i]) == 0 ? j : par[i];
            }
            c.first[i] = c.next[i] = tail[i] = -1;
            c.key[i] = i;
        }
        for (int i = 0; i < n; i++) { /* a subtree sorts by its most recent member (the smallest index) */
            int guard = 0;
            for (int p = par[i]; p >= 0 && guard++ < n; p = par[p]) {
                c.key[p] = c.key[p] < i ? c.key[p] : i;
            }
        }
        for (int i = 0; i < n; i++) {
            ord[i] = i;
        }
        for (int i = 1; i < n; i++) { /* insertion sort by key: stable and cheap for a picker's size */
            int v = ord[i], j = i - 1;
            for (; j >= 0 && c.key[ord[j]] > c.key[v]; j--) {
                ord[j + 1] = ord[j];
            }
            ord[j + 1] = v;
        }
        for (int k = 0; k < n; k++) {
            int i = ord[k], p = par[i];
            if (p < 0) {
                if (roots_tail >= 0) {
                    c.next[roots_tail] = i;
                } else {
                    roots_first = i;
                }
                roots_tail = i;
            } else {
                if (tail[p] >= 0) {
                    c.next[tail[p]] = i;
                } else {
                    c.first[p] = i;
                }
                tail[p] = i;
            }
        }
        for (int r = roots_first; r >= 0; r = c.next[r]) {
            pick_walk(&c, r, 0, "", c.next[r] < 0);
        }
        if (c.out == n) {
            for (int i = 0; i < n; i++) {
                free(a->pick_rows[i]);
            }
            memcpy(a->pick_ids, c.nids, (size_t)n * sizeof *c.nids);
            memcpy(a->pick_rows, c.nrows, (size_t)n * sizeof *c.nrows);
            if (a->pick_portal && c.nportal) {
                memcpy(a->pick_portal, c.nportal, (size_t)n * sizeof *c.nportal);
            }
        } else { /* a cycle left rows out: keep the flat list */
            for (int i = 0; i < c.out; i++) {
                free(c.nrows[i]);
            }
        }
    }
    free(par);
    free(tail);
    free(ord);
    free(c.first);
    free(c.next);
    free(c.key);
    free(c.nids);
    free(c.nrows);
    free(c.nportal);
}

enum { LIST_RESUME, LIST_TRASH, LIST_ARCHIVED };

/* The picker over the conversations (/resume), the deleted ones (/trash) or the archived ones
 * (/archived), by MODE; closed with a notice when there are none. */
static int has_ci(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        if (strncasecmp(hay, needle, n) == 0) {
            return 1;
        }
    }
    return n == 0;
}

static void open_list(app *a, int mode) {
    int trash = mode == LIST_TRASH, all = mode == LIST_RESUME && a->pick_all;
    const char *args[] = {"sessions", all ? "--all" : trash ? "trash" : mode == LIST_ARCHIVED ? "archived" : "--json",
                          all || mode ? "--json" : NULL, NULL};
    char *out = NULL, **parents = NULL, here[PATH_MAX];
    long long *updated = NULL;
    pick_free(a);
    if (all && !realpath(a->o->workspace, here)) {
        (void)snprintf(here, sizeof here, "%s", a->o->workspace);
    }
    if (all && a->pick_all_cache) {
        out = strdup(a->pick_all_cache); /* every keystroke of a search reads the same list */
    } else if (run_sync(a, args, &out) == 0 && all) {
        a->pick_all_cache = out ? strdup(out) : NULL;
    }
    if (out) {
        for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
            char *id, *title, *forked, *ws = NULL, row[512], **ids, **rows, **pp, **wss, when[32] = "";
            unsigned char *pts;
            long long *ups, ums = 0;
            nl = strchr(line, '\n');
            if (nl) {
                *nl = '\0';
            }
            id = jget(a, line, "$.id");
            title = jget(a, line, "$.title");
            forked = trash || all ? NULL : jget(a, line, "$.forkedFrom");
            if (!trash) {
                ums = jnum(a, line, "$.updatedMs");
                time_t t = (time_t)(ums / 1000);
                struct tm tmv;
                if (t > 0 && localtime_r(&t, &tmv)) {
                    (void)strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
                }
            }
            if (all) { /* a folder's conversation: its name, else what it opened with */
                char *name = jget(a, line, "$.name"), *first = jget(a, line, "$.first"), real[PATH_MAX];
                free(title);
                title = name && *name ? name : first;
                free(title == name ? first : name);
                ws = jget(a, line, "$.workspace");
                if (ws && realpath(ws, real) && strcmp(real, here) == 0) {
                    free(ws);
                    ws = NULL; /* this folder's */
                } else if (!ws) {
                    ws = strdup("");
                }
            }
            if (trash) {
                time_t t = (time_t)(jnum(a, line, "$.deletedMs") / 1000);
                struct tm tmv;
                if (localtime_r(&t, &tmv)) {
                    (void)strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
                }
                (void)snprintf(row, sizeof row, "%s  deleted %s  %s", id ? id : "", when, title ? title : "-");
            } else {
                const char *dir = ws ? strrchr(ws, '/') : NULL;
                (void)snprintf(row, sizeof row, "%s  %3lld  %s  %s%s%s%s", id ? id : "", jnum(a, line, "$.requests"), when, title ? title : "-",
                               ws ? "  in " : "", ws ? (dir && dir[1] ? dir + 1 : ws) : "",
                               jnum(a, line, all ? "$.running" : "$.live") == 1 ? "  \xe2\x97\x8f running in another pic" : "");
            }
            for (char *c = row; *c; c++) {
                *c = *c == '\n' ? ' ' : *c;
            }
            if (id && a->pick_filter[0] && !has_ci(row, a->pick_filter) && !(ws && has_ci(ws, a->pick_filter))) {
                free(id);
                id = NULL; /* not what was typed */
            }
            ids = id ? realloc(a->pick_ids, (size_t)(a->npick + 1) * sizeof *ids) : NULL;
            if (ids) {
                a->pick_ids = ids;
            }
            rows = id ? realloc(a->pick_rows, (size_t)(a->npick + 1) * sizeof *rows) : NULL;
            if (rows) {
                a->pick_rows = rows;
            }
            pp = id ? realloc(parents, (size_t)(a->npick + 1) * sizeof *pp) : NULL;
            if (pp) {
                parents = pp;
            }
            pts = id ? realloc(a->pick_portal, (size_t)(a->npick + 1) * sizeof *pts) : NULL;
            if (pts) {
                a->pick_portal = pts;
            }
            ups = id ? realloc(updated, (size_t)(a->npick + 1) * sizeof *ups) : NULL;
            if (ups) {
                updated = ups;
            }
            wss = id && all ? realloc(a->pick_ws, (size_t)(a->npick + 1) * sizeof *wss) : NULL;
            if (wss) {
                a->pick_ws = wss;
            }
            if (id && ids && rows && pp && pts && ups && (!all || wss)) {
                a->pick_ids[a->npick] = id;
                a->pick_rows[a->npick] = strdup(row);
                parents[a->npick] = forked;
                a->pick_portal[a->npick] = 0;
                updated[a->npick] = ums;
                if (all) {
                    a->pick_ws[a->npick] = ws;
                    ws = NULL;
                }
                a->npick++;
                id = forked = NULL;
            }
            free(id);
            free(title);
            free(forked);
            free(ws);
        }
    }
    free(out);
    if (mode == LIST_RESUME && !all && cl_db) {
        char *sdata = cl_ask("get_subagents", "\"all\":true", NULL, 0);
        sqlite3_stmt *q = NULL;
        int added_portal = 0;
        if (sdata &&
            sqlite3_prepare_v2(
                cl_db,
                "SELECT json_extract(value,'$.id'), coalesce(json_extract(value,'$.harness'),'pic'),"
                " coalesce(json_extract(value,'$.title'),''), coalesce(json_extract(value,'$.turns'),0),"
                " coalesce(json_extract(value,'$.updatedMs'),0), coalesce(json_extract(value,'$.live'),0)"
                " FROM json_each(?1, '$.subagents')"
                " WHERE json_extract(value,'$.deliverMode') = 'portal'"
                "   AND (coalesce(json_extract(value,'$.live'),0) = 1"
                "        OR coalesce(json_extract(value,'$.resumable'),0) = 1)"
                " ORDER BY coalesce(json_extract(value,'$.updatedMs'),0) DESC",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, sdata, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *pid = (const char *)sqlite3_column_text(q, 0);
                const char *har = (const char *)sqlite3_column_text(q, 1);
                const char *tit = (const char *)sqlite3_column_text(q, 2);
                long long turns = sqlite3_column_int64(q, 3);
                long long ums = sqlite3_column_int64(q, 4);
                int is_live = sqlite3_column_int(q, 5) == 1;
                char when[32] = "", row[512], c_tit[200], c_har[64];
                char **ids, **rows, **pp;
                unsigned char *pts;
                long long *ups;
                if (!pid || !*pid) {
                    continue;
                }
                {
                    time_t t = (time_t)(ums / 1000);
                    struct tm tmv;
                    if (t > 0 && localtime_r(&t, &tmv)) {
                        (void)strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
                    }
                }
                ag_sanitize_1line(har && *har ? har : "pic", c_har, sizeof c_har, 32);
                ag_sanitize_1line(tit && *tit ? tit : "-", c_tit, sizeof c_tit, 120);
                (void)snprintf(row, sizeof row, "%s  %3lld  %s  [portal \xc2\xb7 %s] %s%s", pid, turns, when, c_har, c_tit,
                               is_live ? "  \xe2\x97\x8f live" : "");
                for (char *c = row; *c; c++) {
                    *c = *c == '\n' ? ' ' : *c;
                }
                if (a->pick_filter[0] && !has_ci(row, a->pick_filter)) {
                    continue;
                }
                ids = realloc(a->pick_ids, (size_t)(a->npick + 1) * sizeof *ids);
                if (ids) {
                    a->pick_ids = ids;
                }
                rows = realloc(a->pick_rows, (size_t)(a->npick + 1) * sizeof *rows);
                if (rows) {
                    a->pick_rows = rows;
                }
                pp = realloc(parents, (size_t)(a->npick + 1) * sizeof *pp);
                if (pp) {
                    parents = pp;
                }
                pts = realloc(a->pick_portal, (size_t)(a->npick + 1) * sizeof *pts);
                if (pts) {
                    a->pick_portal = pts;
                }
                ups = realloc(updated, (size_t)(a->npick + 1) * sizeof *ups);
                if (ups) {
                    updated = ups;
                }
                if (ids && rows && pp && pts && ups) {
                    a->pick_ids[a->npick] = strdup(pid);
                    a->pick_rows[a->npick] = strdup(row);
                    parents[a->npick] = NULL;
                    a->pick_portal[a->npick] = 1;
                    updated[a->npick] = ums;
                    a->npick++;
                    added_portal = 1;
                }
            }
        }
        sqlite3_finalize(q);
        free(sdata);
        if (added_portal && a->npick > 1 && updated) {
            /* Stable insertion sort by updatedMs descending so portals interleave chronologically. */
            for (int i = 1; i < a->npick; i++) {
                char *tid = a->pick_ids[i], *trow = a->pick_rows[i], *tpar = parents[i];
                unsigned char tpt = a->pick_portal[i];
                long long tu = updated[i];
                int j = i - 1;
                while (j >= 0 && updated[j] < tu) {
                    a->pick_ids[j + 1] = a->pick_ids[j];
                    a->pick_rows[j + 1] = a->pick_rows[j];
                    parents[j + 1] = parents[j];
                    a->pick_portal[j + 1] = a->pick_portal[j];
                    updated[j + 1] = updated[j];
                    j--;
                }
                a->pick_ids[j + 1] = tid;
                a->pick_rows[j + 1] = trow;
                parents[j + 1] = tpar;
                a->pick_portal[j + 1] = tpt;
                updated[j + 1] = tu;
            }
        }
    }
    free(updated);
    if (!trash && !all) {
        pick_tree(a, parents);
    }
    for (int i = 0; i < a->npick; i++) {
        free(parents[i]);
    }
    free(parents);
    if (a->npick == 0 && !a->pick_filter[0]) { /* the last one deleted closes the picker: u goes with it */
        char *undo = strstr(a->pick_msg, "u to undo");
        if (undo) {
            (void)snprintf(undo, sizeof a->pick_msg - (size_t)(undo - a->pick_msg), "%s",
                           a->npick_undo > 1 ? "/trash brings them back." : "/restore brings it back.");
        }
        if (a->pick_msg[0]) {
            notice(a, DIM, "%s", a->pick_msg);
        }
        notice(a, DIM, trash ? "no deleted conversations" : mode == LIST_ARCHIVED ? "no archived conversations" : "no conversations yet");
        pick_undo_free(a);
        a->pick_msg[0] = '\0';
        return;
    }
    a->pick_mark = calloc((size_t)a->npick, 1);
    a->pick_trash = trash;
    a->pick_archived = mode == LIST_ARCHIVED;
    a->picking = 1;
}

static void open_picker(app *a) { open_list(a, LIST_RESUME); }

/* The conversation pic deleted or restored, from its line "VERB ID  TITLE  ...": 0, or -1. */
static int done_line(const char *line, const char *verb, char *id, size_t idcap, char *title, size_t tcap) {
    size_t v = strlen(verb), n;
    const char *t, *end;
    if (strncmp(line, verb, v) != 0 || line[v] != ' ') {
        return -1;
    }
    line += v + 1;
    n = strcspn(line, " \n");
    (void)snprintf(id, idcap, "%.*s", (int)n, line);
    t = line + n;
    t += strspn(t, " ");
    end = strstr(t, "  (");
    n = end ? (size_t)(end - t) : strcspn(t, "\n");
    (void)snprintf(title, tcap, "%.*s", (int)n, t);
    return id[0] ? 0 : -1;
}

/* What pic said on stderr, as one line without its "pic: ". */
static void err_line(const char *err, char *out, size_t cap) {
    if (strncmp(err, "pic: ", 5) == 0) {
        err += 5;
    }
    (void)snprintf(out, cap, "%.*s", (int)strcspn(err, "\n"), err);
}

/* This conversation was deleted: the next message starts a new one, as after /new. */
static void deleted_current(app *a) {
    a->conversation[0] = a->name[0] = a->pending_name[0] = a->conv_title[0] = a->unfinished[0] = '\0';
    a->ag.hud_n = a->ag.running = a->ag.perm = 0;
    a->in = a->out = a->context = 0;
    a->cost = 0;
    notice(a, DIM, "\xe2\x94\x80 this conversation was deleted; your next message starts a new one \xe2\x94\x80");
}

/* The picker again after a change, the cursor near where it was (on ID when it is listed). */
static void pick_reload(app *a, const char *id) {
    int at = a->pick_at;
    open_list(a, a->pick_archived ? LIST_ARCHIVED : LIST_RESUME);
    if (!a->picking) {
        return;
    }
    a->pick_at = at < a->npick ? at : a->npick - 1;
    for (int i = 0; id && i < a->npick; i++) {
        a->pick_at = strcmp(a->pick_ids[i], id) == 0 ? i : a->pick_at;
    }
}

/* d in the picker: the marked conversations, or the selected one, deleted; u undoes it. */
/* a in the picker: the selected conversation archived (in /resume) or unarchived (in /archived). */
static void pick_archive(app *a) {
    if (a->pick_portal && a->pick_portal[a->pick_at]) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "Portals cannot be archived here; use /agents to manage them.");
        return;
    }
    const char *args[] = {a->pick_archived ? "unarchive" : "archive", a->pick_ids[a->pick_at], NULL};
    char *out = NULL, *err = NULL, id[64], title[200], why[256] = "";
    char *at = a->npick > a->pick_at + 1 ? strdup(a->pick_ids[a->pick_at + 1]) : NULL;
    (void)run_capture(a, args, &out, &err);
    if (out && done_line(out, a->pick_archived ? "unarchived" : "archived", id, sizeof id, title, sizeof title) == 0) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, a->pick_archived ? "Unarchived \"%s\"." : "Archived \"%s\". /archived lists it.",
                       *title && strcmp(title, "-") != 0 ? title : id);
    } else {
        if (err && *err) {
            err_line(err, why, sizeof why);
        }
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "%s", why[0] ? why : "nothing changed");
    }
    free(out);
    free(err);
    pick_reload(a, at);
    free(at);
}

static void pick_delete(app *a) {
    if (a->npick <= 0) {
        return;
    }
    const char **args = calloc((size_t)a->npick + 3, sizeof *args);
    char *out = NULL, *err = NULL, id[64], title[200], why[256] = "";
    int n = 0, marked = 0, current = 0;
    if (!args) {
        return;
    }
    args[n++] = "sessions";
    args[n++] = "delete";
    for (int i = 0; i < a->npick; i++) {
        marked += a->pick_mark && a->pick_mark[i];
    }
    for (int i = 0; i < a->npick; i++) {
        if ((marked ? a->pick_mark[i] : i == a->pick_at) && !(a->pick_portal && a->pick_portal[i])) {
            args[n++] = a->pick_ids[i];
        }
    }
    if (n == 2) {
        free(args);
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "Portals cannot be deleted here; use /agents to manage them.");
        return;
    }
    (void)run_capture(a, args, &out, &err);
    free(args);
    pick_undo_free(a);
    for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
        char **grown;
        nl = strchr(line, '\n');
        if (done_line(line, "deleted", id, sizeof id, title, sizeof title) != 0 ||
            !(grown = realloc(a->pick_undo, (size_t)(a->npick_undo + 1) * sizeof *grown))) {
            continue;
        }
        a->pick_undo = grown;
        a->pick_undo[a->npick_undo++] = strdup(id);
        current |= strcmp(id, a->conversation) == 0;
    }
    if (err && *err) {
        err_line(err, why, sizeof why);
    }
    if (a->npick_undo == 1) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "Deleted \"%s\". u to undo%s%s", title, why[0] ? " \xc2\xb7 " : "", why);
    } else if (a->npick_undo > 1) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "Deleted %d conversations. u to undo%s%s", a->npick_undo,
                       why[0] ? " \xc2\xb7 " : "", why);
    } else {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "%s", why[0] ? why : "nothing was deleted");
    }
    free(out);
    free(err);
    if (current) {
        deleted_current(a);
    }
    pick_reload(a, NULL);
}

/* u in the picker: what the last d deleted, back. */
static void pick_restore(app *a) {
    char id[64] = "", title[200] = "", why[256] = "", first[64] = "";
    int restored = 0;
    if (a->npick_undo == 0) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "nothing to undo");
        return;
    }
    for (int i = 0; i < a->npick_undo; i++) {
        const char *args[] = {"sessions", "restore", a->pick_undo[i], NULL};
        char *out = NULL, *err = NULL;
        if (run_capture(a, args, &out, &err) == 0 && done_line(out, "restored", id, sizeof id, title, sizeof title) == 0) {
            if (!restored++) {
                (void)snprintf(first, sizeof first, "%s", id);
            }
        } else if (err && *err) {
            err_line(err, why, sizeof why);
        }
        free(out);
        free(err);
    }
    pick_undo_free(a);
    if (restored == 1) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "Restored \"%s\".", title);
    } else if (restored > 1) {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "Restored %d conversations.", restored);
    } else {
        (void)snprintf(a->pick_msg, sizeof a->pick_msg, "%s", why[0] ? why : "nothing was restored");
    }
    pick_reload(a, first[0] ? first : NULL);
}

/* /delete [ID|NAME] (default: this conversation). */
static void trash_delete(app *a, const char *what) {
    const char *args[] = {"sessions", "delete", what, NULL};
    char *out = NULL, *err = NULL, id[64], title[200], why[256];
    if (run_capture(a, args, &out, &err) == 0 && done_line(out, "deleted", id, sizeof id, title, sizeof title) == 0) {
        notice(a, DIM, "Deleted \"%s\". /restore brings it back.", title);
        if (strcmp(id, a->conversation) == 0) {
            deleted_current(a);
        }
    } else {
        err_line(err ? err : "", why, sizeof why);
        notice(a, RED, "%s", why[0] ? why : "could not delete it");
    }
    free(out);
    free(err);
}

/* /restore [ID|NAME] (default: the one deleted last), and enter in /trash. */
static void trash_restore(app *a, const char *what) {
    const char *args[] = {"sessions", "restore", what && *what ? what : NULL, NULL};
    char *out = NULL, *err = NULL, id[64], title[200], why[256];
    if (run_capture(a, args, &out, &err) == 0 && done_line(out, "restored", id, sizeof id, title, sizeof title) == 0) {
        notice(a, DIM, "Restored \"%s\". /resume %s opens it.", title, id);
    } else {
        err_line(err ? err : "", why, sizeof why);
        notice(a, RED, "%s", why[0] ? why : "could not restore it");
    }
    free(out);
    free(err);
}

static int key_model_provider(const char *model, char *out, size_t cap, pic_model *m);

/* A conversation taken up goes on with its own model, key and thinking level (from pic sessions
 * --json), unless --model was given; one that cannot be had now is said, with the model it goes on
 * with and how to change it: never another model in silence. */
static void tui_resume_choice(app *a, const char *model, const char *credential, const char *thinking) {
    char why[400], label[PIC_CRED_LABEL_CAP] = "", named[PIC_CRED_LABEL_CAP + 16] = "";
    const char *colon = credential ? strchr(credential, ':') : NULL;
    pic_model m;
    pic_cred_used inuse;
    if (a->o->model_named || !model || !*model) {
        if (a->o->model_note && !a->told_model) {
            a->told_model = 1;
            notice(a, strncmp(a->o->model_note, "No key", 6) == 0 ? YELLOW : DIM, "%s", a->o->model_note);
        }
        return;
    }
    a->told_model = 1;
    if (colon) {
        (void)snprintf(label, sizeof label, "%s", colon + 1);
    }
    if (pic_model_usable(model, label, why, sizeof why) != PIC_MODEL_USABLE) {
        notice(a, YELLOW, "%s; it goes on with %s: /model picks another model, /login adds a key", why, a->model);
        return;
    }
    (void)snprintf(a->model, sizeof a->model, "%s", model);
    if (thinking && *thinking) {
        (void)snprintf(a->think_level, sizeof a->think_level, "%s", thinking);
    }
    if (label[0] && key_model_provider(model, a->key_run_provider, sizeof a->key_run_provider, &m) == 0) {
        if (pic_cred_active(m.provider, m.key_env, m.key_literal, &inuse) != 0 || strcmp(inuse.label, label) != 0) {
            (void)snprintf(named, sizeof named, ", key \"%s\"", label);
        }
        (void)snprintf(a->key_run, sizeof a->key_run, "%s", label);
        (void)pic_cred_override(m.provider, label);
    }
    notice(a, DIM, "model %s%s (this conversation's own; /model to change)", model, named);
}

static void resume(app *a, const char *id) {
    const char *args[] = {"sessions", "--json", NULL};
    char *out = NULL, *own_model = NULL, *own_key = NULL, *own_level = NULL;
    if (a->conversation[0] && strcmp(a->conversation, id) != 0 && !a->working) {
        hook_end(a, "other");
    }
    (void)snprintf(a->conversation, sizeof a->conversation, "%s", id);
    a->name[0] = a->pending_name[0] = a->conv_title[0] = a->unfinished[0] = '\0';
    ag_fetch_counts(a);
    if (run_sync(a, args, &out) == 0) {
        for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
            char *lid, *name, *title;
            nl = strchr(line, '\n');
            if (nl) {
                *nl = '\0';
            }
            lid = jget(a, line, "$.id");
            name = jget(a, line, "$.name");
            title = jget(a, line, "$.title");
            if (lid && strcmp(lid, id) == 0 && name) {
                (void)snprintf(a->name, sizeof a->name, "%s", name);
            }
            if (lid && strcmp(lid, id) == 0 && title) {
                (void)snprintf(a->conv_title, sizeof a->conv_title, "%s", title);
            }
            if (lid && strcmp(lid, id) == 0 && !own_model) {
                own_model = jget(a, line, "$.model");
                own_key = jget(a, line, "$.credential");
                own_level = jget(a, line, "$.thinking");
            }
            if (lid && strcmp(lid, id) == 0 && !a->working) {
                (void)read_unfinished(a, line);
            }
            free(lid);
            free(name);
            free(title);
        }
    }
    free(out);
    notice(a, DIM, "\xe2\x94\x80 continuing %s \xe2\x94\x80", id);
    tui_resume_choice(a, own_model, own_key, own_level);
    free(own_model);
    free(own_key);
    free(own_level);
    app_show_history(a);
    if (a->unfinished[0]) { /* a crash cut it off: "a run that dies is picked up by the next pic" */
        notice(a, YELLOW, "the last request was interrupted: Enter to resume, Esc to drop it");
    }
}

/* The conversation WORD names (an id, a name or the start of an id), in the listed ones and the
 * archived: its id in ID, 1; or 0. */
static int resume_find(app *a, const char *word, char *id, size_t cap, int *ambiguous) {
    static const char *const lists[][3] = {{"sessions", "--json", NULL}, {"sessions", "archived", "--json"}};
    int hits = 0;
    for (size_t l = 0; l < 2 && !hits; l++) {
        const char *args[] = {lists[l][0], lists[l][1], lists[l][2], NULL};
        char *out = NULL, found[64] = "";
        int prefix = 0, exact = 0;
        if (run_sync(a, args, &out) == 0) {
            for (char *line = out, *nl; line && *line; line = nl ? nl + 1 : NULL) {
                char *lid, *name;
                nl = strchr(line, '\n');
                if (nl) {
                    *nl = '\0';
                }
                lid = jget(a, line, "$.id");
                name = jget(a, line, "$.name");
                if (lid && (strcmp(lid, word) == 0 || (name && strcmp(name, word) == 0))) {
                    (void)snprintf(found, sizeof found, "%s", lid);
                    exact = 1;
                } else if (lid && !exact && strncmp(lid, word, strlen(word)) == 0) {
                    prefix++;
                    (void)snprintf(found, sizeof found, "%s", lid);
                }
                free(lid);
                free(name);
            }
        }
        free(out);
        if (found[0] && (exact || prefix == 1)) {
            (void)snprintf(id, cap, "%s", found);
            hits = 1;
        } else if (prefix > 1) {
            *ambiguous = prefix;
        }
    }
    return hits;
}

/* /resume WORD and --session WORD: the conversation WORD names, else the list filtered by it, so a
 * wrong id never becomes a conversation that does not exist. */
static void resume_word(app *a, const char *word) {
    char id[64];
    int ambiguous = 0;
    if (resume_find(a, word, id, sizeof id, &ambiguous)) {
        resume(a, id);
        return;
    }
    if (!ambiguous) {
        char *m = cl_member("subagentId", word);
        char *data = m ? cl_ask("inspect_subagent", m, NULL, 0) : NULL;
        free(m);
        if (data) {
            char *dm = cl_get(data, "$.subagent.deliverMode");
            int is_portal = dm && strcmp(dm, "portal") == 0;
            free(dm);
            free(data);
            if (is_portal && portal_open(a, word, 0) == 0) {
                return;
            }
        }
    }
    if (ambiguous) {
        notice(a, RED, "ambiguous: %d conversations start with %s", ambiguous, word);
    } else {
        notice(a, RED, "no conversation is called %s", word);
    }
    (void)snprintf(a->pick_filter, sizeof a->pick_filter, "%s", word);
    a->pick_filtering = 1;
    open_list(a, LIST_RESUME);
    if (!a->picking || a->npick == 0) { /* nothing like it: all of them */
        a->pick_filter[0] = '\0';
        a->pick_filtering = 0;
        open_list(a, LIST_RESUME);
    }
}

/* ---- the model picker (Pi's, see model-selector.ts) ----------------------
 * A layer over everything but the settings panel, as that panel is (tui/modelpanel.h): it opens while a
 * reply runs, takes every key while open, and a model chosen in it applies from the next request. */

static void app_models_free(app *a) {
    for (int i = 0; i < a->nmodels; i++) {
        free(a->mp_models[i]);
        free(a->mp_names[i]);
        free(a->mp_search[i]);
        free(a->mp_price[i]);
        free(a->mp_status[i]);
        free(a->mp_key[i]);
    }
    free(a->mp_models);
    free(a->mp_names);
    free(a->mp_search);
    free(a->mp_price);
    free(a->mp_status);
    free(a->mp_key);
    free(a->mp_avail);
    free(a->mp_warn);
    free(a->mp_window);
    free(a->mp_order);
    a->mp_models = a->mp_names = a->mp_search = a->mp_price = a->mp_status = a->mp_key = NULL;
    a->mp_avail = a->mp_warn = NULL;
    a->mp_window = NULL;
    a->mp_order = NULL;
    a->nmodels = 0;
    a->mp_n = 0;
}

/* Rank for Pi's order: the current model, then the default, then the rest. */
static int model_rank(const app *a, const char *m) {
    return strcmp(m, a->model) == 0 ? 0 : strcmp(m, a->default_model) == 0 ? 1 : 2;
}

/* The models of providers with a key (pic models --json), in Pi's order:
 * current, default, then by provider (stable). */
static void load_models_in(app *a, int ranked, int all);

static void load_models(app *a) { load_models_in(a, 1, 0); }

/* A price per million tokens, short: $15, $2.5, $0.05. */
static void fmt_price(double v, char *out, size_t cap) {
    (void)snprintf(out, cap, v >= 10 ? "$%.0f" : v >= 1 ? "$%.3g" : "$%.2g", v);
}

/* The picker's words for how a provider's key stands (pic models --json's key), or NULL. */
static const char *key_mark(const char *key) {
    return !key                                ? NULL
           : strcmp(key, "none") == 0          ? "no key"
           : strcmp(key, "refused") == 0       ? "key refused"
           : strcmp(key, "no credit") == 0     ? "out of credit"
           : strcmp(key, "limited") == 0       ? "rate-limited"
           : strcmp(key, "ChatGPT plan") == 0  ? "ChatGPT plan"
                                               : NULL;
}

/* Room for CAP rows in every row array; 0, or -1 with the arrays as they were. */
static int models_grow(app *a, size_t cap) {
    char **m1 = realloc(a->mp_models, cap * sizeof *m1), **m2, **m3, **m4, **m5;
    int *av, *wr;
    long *w;
    size_t *o;
    if (m1) {
        a->mp_models = m1;
    }
    if ((m2 = realloc(a->mp_names, cap * sizeof *m2))) {
        a->mp_names = m2;
    }
    if ((m3 = realloc(a->mp_search, cap * sizeof *m3))) {
        a->mp_search = m3;
    }
    if ((m4 = realloc(a->mp_price, cap * sizeof *m4))) {
        a->mp_price = m4;
    }
    if ((m5 = realloc(a->mp_status, cap * sizeof *m5))) {
        a->mp_status = m5;
    }
    if ((m5 = realloc(a->mp_key, cap * sizeof *m5))) {
        a->mp_key = m5;
    }
    if ((av = realloc(a->mp_avail, cap * sizeof *av))) {
        a->mp_avail = av;
    }
    if ((wr = realloc(a->mp_warn, cap * sizeof *wr))) {
        a->mp_warn = wr;
    }
    if ((w = realloc(a->mp_window, cap * sizeof *w))) {
        a->mp_window = w;
    }
    if ((o = realloc(a->mp_order, (cap + 1) * sizeof *o))) {
        a->mp_order = o;
    }
    return m1 && m2 && m3 && m4 && m5 && av && wr && w && o ? 0 : -1;
}

/* RANKED: the picker's order (model_rank); otherwise pic models' own, Pi's
 * registry order, which Ctrl+P cycles through. ALL: models whose provider has
 * no key too (pic models --all), which the picker shows once something is typed. */
static void load_models_in(app *a, int ranked, int all) {
    const char *args[] = {"models", "--json", all ? "--all" : NULL, NULL};
    char *out = NULL;
    size_t cap = 0;
    app_models_free(a);
    a->mp_all = all;
    if (run_sync(a, args, &out) != 0 || !out) {
        free(out);
        return;
    }
    for (char *line = out, *nl; *line; line = nl + 1) {
        char *m, *name, *provider, *id;
        nl = strchr(line, '\n');
        if (!nl) {
            break;
        }
        *nl = '\0';
        if ((size_t)a->nmodels == cap) {
            if (models_grow(a, cap ? cap * 2 : 128) != 0) {
                break;
            }
            cap = cap ? cap * 2 : 128;
        }
        m = jget(a, line, "$.model");
        name = jget(a, line, "$.name");
        provider = jget(a, line, "$.provider");
        id = jget(a, line, "$.id");
        if (m && name && provider && id) {
            char search[1024], price[40] = "", status[160] = "", in[16], outp[16];
            char *key = jget(a, line, "$.key"), *avail = jget(a, line, "$.available"), *ep = jget(a, line, "$.endpoint");
            char *cred = jget(a, line, "$.credential"), *rule = jget(a, line, "$.rule"), keyed[80] = "";
            char *cin = jget(a, line, "$.cost.input"), *cout = jget(a, line, "$.cost.output");
            double ci = cin ? strtod(cin, NULL) : 0, co = cout ? strtod(cout, NULL) : 0;
            const char *mark = key_mark(key);
            if (ci > 0 || co > 0) {
                fmt_price(ci, in, sizeof in);
                fmt_price(co, outp, sizeof outp);
                (void)snprintf(price, sizeof price, "%s/%s", in, outp);
            }
            /* a saved endpoint's list is not checked to answer */
            (void)snprintf(status, sizeof status, "%s%s%s%s", mark ? mark : "", mark && ep ? " \xc2\xb7 " : "",
                           ep ? "from " : "", ep ? ep : "");
            (void)snprintf(search, sizeof search, "%s %s %s %s", id, provider, m, name);
            a->mp_models[a->nmodels] = m;
            a->mp_names[a->nmodels] = name;
            a->mp_search[a->nmodels] = strdup(search);
            a->mp_price[a->nmodels] = strdup(price);
            a->mp_status[a->nmodels] = strdup(status);
            if (cred && strchr(cred, ':')) { /* the key column: its label, and whether a rule chose it */
                (void)snprintf(keyed, sizeof keyed, "%s%s", strchr(cred, ':') + 1, rule ? " by rule" : "");
            }
            a->mp_key[a->nmodels] = strdup(keyed);
            free(cred);
            free(rule);
            a->mp_avail[a->nmodels] = !avail || strcmp(avail, "1") == 0 || strcmp(avail, "true") == 0;
            a->mp_warn[a->nmodels] = key && (strcmp(key, "refused") == 0 || strcmp(key, "no credit") == 0 ||
                                             strcmp(key, "limited") == 0);
            a->mp_window[a->nmodels] = jnum(a, line, "$.contextWindow");
            a->nmodels++;
            m = name = NULL;
            free(key);
            free(avail);
            free(ep);
            free(cin);
            free(cout);
        }
        free(m);
        free(name);
        free(provider);
        free(id);
    }
    free(out);
    /* Stable insertion sort by rank (the list is already by provider). */
    for (int i = 1; ranked && i < a->nmodels; i++) {
        for (int j = i; j > 0 && model_rank(a, a->mp_models[j]) < model_rank(a, a->mp_models[j - 1]); j--) {
            char *t;
            int av;
            long w;
            t = a->mp_models[j], a->mp_models[j] = a->mp_models[j - 1], a->mp_models[j - 1] = t;
            t = a->mp_names[j], a->mp_names[j] = a->mp_names[j - 1], a->mp_names[j - 1] = t;
            t = a->mp_search[j], a->mp_search[j] = a->mp_search[j - 1], a->mp_search[j - 1] = t;
            t = a->mp_price[j], a->mp_price[j] = a->mp_price[j - 1], a->mp_price[j - 1] = t;
            t = a->mp_status[j], a->mp_status[j] = a->mp_status[j - 1], a->mp_status[j - 1] = t;
            t = a->mp_key[j], a->mp_key[j] = a->mp_key[j - 1], a->mp_key[j - 1] = t;
            av = a->mp_avail[j], a->mp_avail[j] = a->mp_avail[j - 1], a->mp_avail[j - 1] = av;
            av = a->mp_warn[j], a->mp_warn[j] = a->mp_warn[j - 1], a->mp_warn[j - 1] = av;
            w = a->mp_window[j], a->mp_window[j] = a->mp_window[j - 1], a->mp_window[j - 1] = w;
        }
    }
    if (!a->mp_order) {
        a->mp_order = malloc(((size_t)a->nmodels + 1) * sizeof *a->mp_order);
    }
}

/* How well the picker's FILTER names model I: 0 exactly (the whole name or
 * its id), 1 as a prefix of the name, the id or a part of the id after a
 * '/', 2 otherwise; 3 more when its provider has no key. */
static int filter_rank(const app *a, size_t i, const char *filter) {
    const char *m = a->mp_models[i], *id = strchr(m, '/');
    size_t n = strlen(filter);
    int r = 2;
    id = id ? id + 1 : m;
    if (n && !strchr(filter, ' ')) {
        if (strcasecmp(m, filter) == 0 || strcasecmp(id, filter) == 0) {
            r = 0;
        } else if (strncasecmp(m, filter, n) == 0) {
            r = 1;
        } else {
            for (const char *p = id; p; p = strchr(p, '/'), p = p ? p + 1 : NULL) {
                if (strncasecmp(p + (*p == '~'), filter, n) == 0) {
                    r = 1;
                    break;
                }
            }
        }
    }
    return r + (a->mp_avail[i] ? 0 : 3);
}

/* The models used lately (get_recent_models), the latest first, for the picker's suggestions. */
static void load_recent(app *a) {
    char *data = cl_ask("get_recent_models", "\"limit\":10", NULL, 0);
    for (size_t i = 0; i < a->mp_nrecent; i++) {
        free(a->mp_recent[i]);
    }
    a->mp_nrecent = 0;
    for (size_t i = 0; data && i < sizeof a->mp_recent / sizeof *a->mp_recent; i++) {
        char path[48], *m;
        (void)snprintf(path, sizeof path, "$.models[%zu].model", i);
        if (!(m = cl_get(data, path))) {
            break;
        }
        a->mp_recent[a->mp_nrecent++] = m;
    }
    free(data);
}

/* A model name's version: the numbers after its stem, read left to right ("5", "4-5", "3.7"). The
 * stem is what comes before the first digit; a date (six digits or more) ends the version and is
 * dropped from REST; a number followed by b is a size (llama-3.3-70b), so the name has no version.
 * 1 when it has one. */
static int model_version(const char *m, size_t *stem, long v[6], int *nv, char *rest, size_t cap) {
    const char *p = m + strcspn(m, "0123456789");
    *stem = (size_t)(p - m);
    *nv = 0;
    while (isdigit((unsigned char)*p) && *nv < 6) {
        size_t n = strspn(p, "0123456789");
        if (n >= 6) { /* a date */
            break;
        }
        if (p[n] == 'b' || p[n] == 'B') { /* a size */
            return 0;
        }
        v[(*nv)++] = atol(p);
        p += n;
        if ((*p == '.' || *p == '-') && isdigit((unsigned char)p[1]) && strspn(p + 1, "0123456789") < 6) {
            p++;
        }
    }
    (void)snprintf(rest, cap, "%s", *p == '-' && strspn(p + 1, "0123456789") >= 6 ? "" : p);
    return *nv > 0;
}

/* Negative when model A is the newer version of B, positive when B is newer, 0 when they are not
 * versions of one name (other stem, other suffix, a size) or are the same: claude-sonnet-5 is newer
 * than claude-sonnet-4-5, tide-10 than tide-9. The order they came in stands for the rest. */
static int newer_first(const char *a, const char *b) {
    long va[6], vb[6];
    int na, nb;
    size_t sa, sb;
    char ra[160], rb[160];
    if (!model_version(a, &sa, va, &na, ra, sizeof ra) || !model_version(b, &sb, vb, &nb, rb, sizeof rb) || sa != sb ||
        strncmp(a, b, sa) != 0 || strcmp(ra, rb) != 0) {
        return 0;
    }
    for (int i = 0; i < na || i < nb; i++) {
        long x = i < na ? va[i] : 0, y = i < nb ? vb[i] : 0;
        if (x != y) {
            return x > y ? -1 : 1;
        }
    }
    return 0;
}

#define PICKER_PORTAL "\x01" "portal:"

static const char *picker_harness(const char *id) {
    return strncmp(id, PICKER_PORTAL, sizeof PICKER_PORTAL - 1) == 0 ? id + sizeof PICKER_PORTAL - 1 : NULL;
}

/* Fuzzy search ranks exact and prefix matches first, then models with a key, then newer versions.
 * With no filter, keep the current selection first and put portals after recent models. */
static void filter_models(app *a) {
    a->mp_sel = 0;
    a->mp_lead = 0;
    if (!a->mp_order) {
        a->mp_n = 0;
        return;
    }
    if (a->mp_filter[strspn(a->mp_filter, " ")] == '\0') {
        if (a->mp_portal) {
            a->mp_n = (size_t)a->nmodels;
            for (int i = 0; i < a->nmodels; i++) {
                a->mp_order[i] = (size_t)i;
                if (a->pt.model[0] && strcmp(a->mp_models[i], a->pt.model) == 0) {
                    a->mp_sel = i;
                }
            }
            return;
        }
        a->mp_n = tui_models_suggest((const char *const *)a->mp_models, a->mp_avail, a->mp_warn, (size_t)a->nmodels, a->model,
                                     a->default_model, (const char *const *)a->mp_recent, a->mp_nrecent, a->mp_order,
                                     &a->mp_lead);
        size_t portals = 0;
        for (int i = 0; i < a->nmodels; i++) {
            portals += picker_harness(a->mp_models[i]) != NULL;
        }
        if (portals) {
            size_t at = a->mp_lead;
            memmove(a->mp_order + at + portals, a->mp_order + at, (a->mp_n - at) * sizeof *a->mp_order);
            a->mp_n += portals;
            for (int i = 0; i < a->nmodels; i++) {
                if (picker_harness(a->mp_models[i])) {
                    a->mp_order[at++] = (size_t)i;
                }
            }
        }
        for (int i = 0; i < a->nmodels; i++) {
            if (a->mp_models[i][0] == '\x01' && !picker_harness(a->mp_models[i])) {
                a->mp_order[a->mp_n++] = (size_t)i;
            }
        }
        return;
    }
    a->mp_n = tui_fuzzy_filter(a->mp_filter, (const char *const *)a->mp_search, (size_t)a->nmodels, a->mp_order);
    {
        int *rk = calloc((size_t)a->nmodels + 1, sizeof *rk); /* each model's rank, worked out once */
        for (size_t i = 0; rk && i < a->mp_n; i++) {
            rk[a->mp_order[i]] = filter_rank(a, a->mp_order[i], a->mp_filter);
        }
        for (size_t i = 1; rk && i < a->mp_n; i++) { /* stable: the fuzzy order within a rank */
            size_t at = a->mp_order[i], j = i;
            while (j > 0 && (rk[a->mp_order[j - 1]] > rk[at] ||
                             (rk[a->mp_order[j - 1]] == rk[at] &&
                              newer_first(a->mp_models[at], a->mp_models[a->mp_order[j - 1]]) < 0))) {
                a->mp_order[j] = a->mp_order[j - 1];
                j--;
            }
            a->mp_order[j] = at;
        }
        free(rk);
    }
}

/* rememberModel (default true): a model chosen here is the one new conversations start on. */
static int remember_model(void) {
    char *v = cl_setting("rememberModel");
    int on = !(v && strcmp(v, "false") == 0);
    free(v);
    return on;
}

static void key_label(const char *action, const tui_keymap *km, char *out, size_t cap);

/* Switches the conversation to model I. With rememberModel on the pick is also saved, so the next
 * conversation starts on it (`pic models --last`); EXPLICIT is Ctrl+S, which with it off saves the
 * default, as it always did; CYCLE is Ctrl+P / Ctrl+N (CYCLE_BACK the latter), which never saves: a stray key must not
 * change every later conversation. A reply running now keeps its model: the change is from the next request. */
#define USE_PICK 0
#define USE_SAVE 1
#define USE_CYCLE 2
#define USE_CYCLE_BACK 3
#define USE_LAUNCH 4 /* --model's word matched one model: used for this run, saved nowhere */
static void use_model(app *a, int i, int explicit_save) {
    char before[16], was[sizeof a->model];
    int offered = 0, remember = remember_model();
    ensure_level(a);
    (void)snprintf(before, sizeof before, "%s", a->level);
    (void)snprintf(was, sizeof was, "%s", a->model);
    (void)snprintf(a->model, sizeof a->model, "%s", a->mp_models[i]);
    a->window = a->mp_window[i];
    a->key_seg_at = 0; /* the footer's key is the new model's */
    if (explicit_save == USE_LAUNCH) {
        notice(a, DIM, "--model %s: using %s", a->mp_filter, a->model);
    } else if (explicit_save >= USE_CYCLE) {
        char back[48];
        key_label(explicit_save == USE_CYCLE ? "app.model.cycleBackward" : "app.model.cycleForward", a->km, back, sizeof back);
        if (strcmp(back, "Unbound") == 0) {
            notice(a, DIM, "model %s, this conversation only (was %s)", a->model, was);
        } else {
            notice(a, DIM, "model %s, this conversation only; %s goes back to %s", a->model, back, was);
        }
    } else if (remember || explicit_save) {
        const char *args[] = {"models", remember ? "--last" : "--default", a->model, NULL};
        char *out = NULL;
        if (run_sync(a, args, &out) == 0) {
            (void)snprintf(a->default_model, sizeof a->default_model, "%s", a->model);
            if (!remember) {
                notice(a, GREEN, "model %s, saved as the default: new conversations, pic ask and pic -p start on it", a->model);
            } else if (explicit_save) {
                notice(a, GREEN, "model %s; already saved: new conversations, pic ask and pic -p start on it", a->model);
            } else if (!a->told_remember) {
                a->told_remember = 1;
                notice(a, DIM, "model %s; new conversations start on it (rememberModel false stops this)", a->model);
            } else {
                notice(a, DIM, "model %s", a->model);
            }
        } else {
            notice(a, RED, "model %s, but it could not be saved for the next conversation", a->model);
        }
        free(out);
    } else {
        notice(a, DIM, "model %s", a->model);
    }
    if (a->working && strcmp(was, a->model) != 0) {
        notice(a, DIM, "The reply running now stays on %s; the next message goes to %s.", was, a->model);
    }
    if (!a->mp_avail[i]) {
        char provider[PIC_CRED_PROVIDER_CAP];
        const char *slash = strchr(a->model, '/');
        (void)snprintf(provider, sizeof provider, "%.*s", slash ? (int)(slash - a->model) : 0, a->model);
        notice(a, YELLOW, "%s has no key yet: your next message opens its login (or /login now)", provider);
    }
    refresh_level(a);
    for (int l = 0; l < a->nlvl; l++) {
        offered |= strcmp(a->lvls[l], before) == 0;
    }
    if (before[0] && a->level[0] && strcmp(before, a->level) != 0) { /* never changed without a word */
        notice(a, DIM, offered ? "thinking level %s, as last used with this model (was %s)"
                               : "thinking level %s: this model does not offer %s",
               a->level, before);
    }
    if (a->unfinished[0] && (a->kp.on || a->kp_model) && a->last_msg) { /* the refused message goes to this model */
        char *msg = strdup(a->last_msg);
        a->kp_model = 0;
        if (msg && drop_unfinished(a) == 0) {
            tui_editor_set(a->ed, msg);
            notice(a, DIM, "Your message is back in the editor: Enter sends it to %s.", a->model);
        }
        free(msg);
    }
}

/* Starts the background catalog refresh unless one runs or the catalog is
 * offline (the setting, or PIC_MODEL_CATALOG=offline, where the child would do nothing).
 * 1 when one is running now. */
static int refresh_catalog(app *a) {
    const char *mode = getenv("PIC_MODEL_CATALOG");
    char *offline = a->refreshing || a->o->offline ? NULL : cl_setting("offline");
    int off = a->o->offline || (mode && strcmp(mode, "offline") == 0) || (offline && strcmp(offline, "true") == 0);
    free(offline);
    if (!a->refreshing && !off) {
        const char *args[] = {"models", "--refresh", "--json", NULL};
        if (spawn(a, &a->refresh, args) == 0) {
            a->refreshing = 1;
        }
    }
    return a->refreshing;
}

/* Picker actions have ids starting with \x01, which no model's does. */
static void picker_extra(app *a, const char *id, const char *label) {
    int at = a->nmodels;
    if (models_grow(a, (size_t)at + 1) != 0) {
        return;
    }
    a->mp_models[at] = strdup(id);
    a->mp_names[at] = strdup(label);
    a->mp_search[at] = strdup(label);
    a->mp_price[at] = strdup("");
    a->mp_status[at] = strdup("");
    a->mp_key[at] = strdup("");
    a->mp_avail[at] = 1;
    a->mp_warn[at] = 0;
    a->mp_window[at] = 0;
    if (a->mp_models[at] && a->mp_names[at] && a->mp_search[at] && a->mp_price[at] && a->mp_status[at] && a->mp_key[at]) {
        a->nmodels++;
    } else {
        free(a->mp_models[at]);
        free(a->mp_names[at]);
        free(a->mp_search[at]);
        free(a->mp_price[at]);
        free(a->mp_status[at]);
        free(a->mp_key[at]);
    }
}

static void picker_extras(app *a) {
    char *data = cl_ask("get_endpoints", "", NULL, 0);
    picker_extra(a, "\x01" "add", "+ Add an endpoint\xe2\x80\xa6");
    if (data && strstr(data, "\"name\":")) {
        picker_extra(a, "\x01" "refresh", "\xe2\x86\xbb Refresh endpoint models");
    }
    free(data);
    data = cl_ask("get_harnesses", "", NULL, 0);
    char *names = data ? cl_sql("SELECT group_concat(json_extract(value, '$.name'), char(10)) "
                                "FROM json_each(?1, '$.harnesses')", data, NULL) : NULL;
    free(data);
    char *next;
    for (char *name = names; name && *name; name = next) {
        next = strchr(name, '\n');
        if (next) {
            *next++ = '\0';
        }
        char *id = sqlite3_mprintf("%s%s", PICKER_PORTAL, name);
        char *label = sqlite3_mprintf("Open %s portal", name);
        if (id && label) {
            picker_extra(a, id, label);
        }
        sqlite3_free(id);
        sqlite3_free(label);
    }
    free(names);
}

static void ep_begin(app *a);
static void ep_refresh(app *a);

static void open_models(app *a, const char *filter) {
    a->mp_portal = 0;
    load_models_in(a, 1, 1);
    load_recent(a);
    picker_extras(a);
    (void)snprintf(a->mp_filter, sizeof a->mp_filter, "%s", filter ? filter : "");
    filter_models(a);
    memset(&a->mpv, 0, sizeof a->mpv);
    a->mp_remember = remember_model();
    a->mp_open = 1;
    (void)refresh_catalog(a);
}

static void portal_open_models(app *a) {
    char copy[1024];
    const char *items[128];
    size_t count;
    if (!a->pt.live && a->pt.resumable && !a->pt.available_models[0]) {
        if (portal_ensure_live(a) != 0) {
            return;
        }
    }
    count = pt_csv_split(a->pt.available_models, copy, sizeof copy, items, sizeof items / sizeof items[0]);
    if (count == 0) {
        const char *cur = a->pt.model[0] ? a->pt.model : "(default)";
        pt_notice(a, DIM, "model: %s (harness lists no selectable models)", cur);
        return;
    }
    app_models_free(a);
    a->mp_all = 0;
    a->mp_portal = 1;
    if (models_grow(a, count) != 0) {
        a->mp_portal = 0;
        return;
    }
    for (size_t i = 0; i < count; i++) {
        int at = a->nmodels;
        a->mp_models[at] = strdup(items[i]);
        a->mp_names[at] = strdup("");
        a->mp_search[at] = strdup(items[i]);
        a->mp_price[at] = strdup("");
        a->mp_status[at] = strdup("");
        a->mp_key[at] = strdup("");
        a->mp_avail[at] = 1;
        a->mp_warn[at] = 0;
        a->mp_window[at] = 0;
        if (a->mp_models[at] && a->mp_names[at] && a->mp_search[at] && a->mp_price[at] && a->mp_status[at] &&
            a->mp_key[at]) {
            a->nmodels++;
        } else {
            free(a->mp_models[at]);
            free(a->mp_names[at]);
            free(a->mp_search[at]);
            free(a->mp_price[at]);
            free(a->mp_status[at]);
            free(a->mp_key[at]);
        }
    }
    if (a->nmodels == 0) {
        app_models_free(a);
        a->mp_portal = 0;
        return;
    }
    a->mp_filter[0] = '\0';
    filter_models(a);
    memset(&a->mpv, 0, sizeof a->mpv);
    a->mp_remember = 0;
    a->mp_open = 1;
}

static void picker_close(app *a) {
    int was_portal = a->mp_portal;
    a->mp_open = 0;
    a->mp_portal = 0;
    a->mp_filter[0] = '\0';
    if (was_portal) {
        app_models_free(a);
    }
}

/* The background catalog refresh: when it ends, the open picker reloads. */
static void pump_refresh(app *a) {
    int status;
    (void)drain(&a->refresh);
    if (waitpid(a->refresh.pid, &status, WNOHANG) != a->refresh.pid) {
        return;
    }
    (void)drain(&a->refresh);
    if (a->refresh.out >= 0) {
        close(a->refresh.out);
    }
    if (a->refresh.err >= 0) {
        close(a->refresh.err);
    }
    free(a->refresh.outbuf.buf);
    free(a->refresh.errbuf.buf);
    memset(&a->refresh, 0, sizeof a->refresh);
    a->refresh.out = a->refresh.err = -1;
    a->refreshing = 0;
    if (a->mp_open && !a->mp_portal) {
        char *selected = a->mp_n ? strdup(a->mp_models[a->mp_order[a->mp_sel]]) : NULL;
        load_models_in(a, 1, 1);
        picker_extras(a);
        filter_models(a);
        for (size_t i = 0; selected && i < a->mp_n; i++) {
            if (strcmp(a->mp_models[a->mp_order[i]], selected) == 0) {
                a->mp_sel = (int)i;
            }
        }
        free(selected);
    }
}

/* What Enter does on the selected row, for the panel's description. */
static void picker_enter(app *a, char *out, size_t cap) {
    const char *m;
    if (!a->mp_n) {
        out[0] = '\0';
        return;
    }
    m = a->mp_models[a->mp_order[a->mp_sel]];
    if (a->mp_portal) {
        const char *h = a->pt.harness[0] ? a->pt.harness : "portal";
        if (strcmp(m, a->pt.model) == 0) {
            (void)snprintf(out, cap, "Active in %s now. enter: keep it", h);
        } else {
            (void)snprintf(out, cap, "enter: switch %s to %s", h, m);
        }
        return;
    }
    const char *harness = picker_harness(m);
    if (harness) {
        (void)snprintf(out, cap, "enter: open %s in Portal Mode; your current conversation keeps its model", harness);
    } else if (strcmp(m, "\x01" "add") == 0) {
        (void)snprintf(out, cap, "enter: add an OpenAI-compatible server by its URL; its models join this list");
    } else if (m[0] == '\x01') {
        (void)snprintf(out, cap, "enter: fetch each saved endpoint's list of models again");
    } else if (a->working && strcmp(m, a->model) != 0) {
        (void)snprintf(out, cap, "The reply running now stays on %s. enter: the next message goes to %s", a->model, m);
    } else if (strcmp(m, a->model) == 0) {
        (void)snprintf(out, cap, "In use now. enter: keep it%s", a->mp_remember ? "; new conversations start on it" : "");
    } else if (!a->mp_avail[a->mp_order[a->mp_sel]]) {
        (void)snprintf(out, cap, "enter: the next message goes to %s; it has no key yet, so that message opens its login", m);
    } else {
        (void)snprintf(out, cap, "enter: the next message goes to %s%s", m,
                       a->mp_remember ? "; new conversations start on it" : "");
    }
}

/* With the view's rows in ROWS (room for mp_n), the panel's list as it is now. */
static void picker_list(app *a, tui_mrow *rows, tui_mlist *m, char *enter, size_t enter_cap) {
    static char hints[400], dstatus[240], more[80]; /* one model is the default */
    int remember = a->mp_remember, all = 0;
    for (size_t k = 0; k < a->mp_n; k++) {
        size_t i = a->mp_order[k];
        const char *st = a->mp_status[i];
        tui_mrow *r = &rows[i];
        memset(r, 0, sizeof *r);
        r->model = a->mp_models[i];
        r->name = a->mp_names[i];
        r->price = a->mp_price[i];
        r->status = st;
        r->window = a->mp_window[i];
        r->avail = a->mp_avail[i];
        r->warn = a->mp_warn[i];
        r->key = a->mp_key && a->mp_key[i][0] ? a->mp_key[i] : NULL; /* which key the model uses (#73) */
        r->group = a->mp_portal ? (a->pt.harness[0] ? a->pt.harness : "portal")
                                : (k < a->mp_lead && a->mp_filter[strspn(a->mp_filter, " ")] == '\0' ? "In use and recent" : NULL);
        if (picker_harness(r->model)) {
            r->group = "Portals";
            r->about = "Start a Portal Mode session without switching this conversation's model.";
        } else if (strcmp(r->model, "\x01" "add") == 0) {
            r->about = "An OpenAI-compatible server you run or reach, such as a local proxy.";
        } else if (r->model[0] == '\x01') {
            r->about = "Each saved endpoint's list of models, fetched again.";
        }
        if (!a->mp_portal && strcmp(r->model, a->default_model) == 0) {
            (void)snprintf(dstatus, sizeof dstatus, "default%s%s", st[0] ? " \xc2\xb7 " : "", st);
            r->status = dstatus;
        }
    }
    if (a->mp_portal) {
        (void)snprintf(hints, sizeof hints,
                       "type to filter \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 move \xc2\xb7 enter: switch \xc2\xb7 esc: close");
    } else {
        (void)snprintf(hints, sizeof hints,
                       "type to filter \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 move \xc2\xb7 enter: use%s \xc2\xb7 esc: close \xc2\xb7 "
                       "prices are $ per million tokens in/out",
                       remember ? "" : " \xc2\xb7 ctrl+s: use and save as the default");
    }
    for (int i = 0; i < a->nmodels; i++) {
        all += a->mp_models[i][0] != '\x01';
    }
    (void)snprintf(more, sizeof more, "type to search all %d models", all);
    picker_enter(a, enter, enter_cap);
    memset(m, 0, sizeof *m);
    m->rows = rows;
    m->order = a->mp_order;
    m->n = a->mp_n;
    m->sel = (size_t)a->mp_sel;
    m->grouped = a->mp_filter[strspn(a->mp_filter, " ")] == '\0';
    m->filter = a->mp_filter;
    m->current = a->mp_portal ? a->pt.model : a->model;
    m->enter = enter;
    m->hints = hints;
    m->more = a->mp_portal ? NULL : (m->grouped ? more : NULL);
    m->empty_hint = a->mp_portal ? "  Backspace widens it; Esc closes." : NULL;
}

/* The picker as a box over the transcript (fullscreen, room for it) or in the rows above the footer, as
 * the settings panel is: FORM, WIDTH and LIST rows of list, appended to OUT. */
static void picker_draw(app *a, int form, size_t width, size_t list, tui_lines *out, int *crow, int *ccol) {
    tui_mrow *rows = calloc((size_t)a->nmodels + 1, sizeof *rows);
    tui_mlist m;
    char enter[600];
    if (!rows) {
        return;
    }
    picker_list(a, rows, &m, enter, sizeof enter);
    (void)tui_mpanel_lines(&a->mpv, &m, form, width, list, out, crow, ccol);
    free(rows);
}

/* The box's size for the window: its list rows and its whole height, from the list's length. */
static size_t picker_box_list(app *a, size_t w, size_t h) {
    tui_mrow *rows = calloc((size_t)a->nmodels + 1, sizeof *rows);
    tui_mlist m;
    char enter[600];
    size_t len, chrome, list = 1;
    if (!rows) {
        return 1;
    }
    picker_list(a, rows, &m, enter, sizeof enter);
    len = tui_mpanel_list_len(&m);
    chrome = tui_mpanel_chrome(&m, w);
    len = len < 3 ? 3 : len; /* room to say there is no match */
    if (h > chrome) {
        list = h - chrome < len ? h - chrome : len;
    }
    free(rows);
    return list;
}

static void picker_type(app *a, const char *text, size_t n) {
    size_t len = strlen(a->mp_filter);
    for (size_t i = 0; i < n && len + 1 < sizeof a->mp_filter; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x20 || c == 0x7f) {
            continue;
        }
        a->mp_filter[len++] = (char)c;
    }
    a->mp_filter[len] = '\0';
    { /* no half a character at the end, when the filter is full */
        size_t at = len;
        while (at > 0 && ((unsigned char)a->mp_filter[at - 1] & 0xC0) == 0x80) {
            at--;
        }
        if (at > 0 && (unsigned char)a->mp_filter[at - 1] >= 0xC0) {
            unsigned char c = (unsigned char)a->mp_filter[at - 1];
            size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
            if (len - (at - 1) < need) {
                a->mp_filter[at - 1] = '\0';
            }
        }
    }
    filter_models(a);
}

/* Enter (or Ctrl+S) on the selected row. With no row nothing happens: the panel says nothing matches. */
static void picker_choose(app *a, int save) {
    const char *m;
    if (!a->mp_n) {
        return;
    }
    m = a->mp_models[a->mp_order[a->mp_sel]];
    if (a->mp_portal) {
        char chosen[160];
        (void)snprintf(chosen, sizeof chosen, "%s", m);
        picker_close(a);
        if (a->pt.on && strcmp(chosen, a->pt.model) != 0 && portal_configure(a, chosen, NULL, NULL) == 0) {
            pt_notice(a, DIM, "model: %s", a->pt.model[0] ? a->pt.model : chosen);
        }
        return;
    }
    const char *harness = picker_harness(m);
    if (harness) {
        if (!save) {
            picker_close(a);
            (void)portal_spawn_and_open(a, harness, NULL, 0);
        }
        return;
    }
    if (m[0] == '\x01') {
        if (strcmp(m + 1, "add") == 0) {
            picker_close(a);
            ep_begin(a);
        } else {
            ep_refresh(a);
        }
        return;
    }
    {
        int i = (int)a->mp_order[a->mp_sel];
        picker_close(a);
        use_model(a, i, save);
    }
}

/* Every key and paste while the picker is open, as decoded: none reaches the editor or the running
 * request. Esc and Ctrl+C close it and never interrupt; the wheel and a click work on it alone. */
static void picker_key(app *a, const tui_key *k) {
    a->esc_at = 0;
    a->ctrl_c_at = 0;
    if (k->kind == TUI_KEY_MOUSE) {
        int line, col, hit = tui_render_hit(a->r, k->mx, k->my, &line, &col);
        if (hit == TUI_HIT_VIEW) {
            return; /* a click outside does nothing; the selection behind stays */
        }
        if (k->mouse == TUI_MOUSE_WHEEL && a->mp_n) {
            a->mp_sel = (a->mp_sel + (int)a->mp_n + (k->button < 0 ? -1 : 1)) % (int)a->mp_n;
        } else if (k->mouse == TUI_MOUSE_PRESS && k->button == 0 && line >= 0) {
            tui_mrow *rows = calloc((size_t)a->nmodels + 1, sizeof *rows);
            tui_mlist m;
            char enter[600];
            if (rows) {
                long at;
                picker_list(a, rows, &m, enter, sizeof enter);
                at = tui_mpanel_click(&a->mpv, &m, (size_t)line);
                free(rows);
                if (at >= 0) {
                    a->mp_sel = (int)at;
                }
            }
        }
        return;
    }
    if (a->km && tui_keymap_has(a->km, "app.model.select", k)) {
        picker_close(a);
        return;
    }
    switch (k->kind) {
    case TUI_KEY_UP:
        a->mp_sel = a->mp_n ? (a->mp_sel + (int)a->mp_n - 1) % (int)a->mp_n : 0;
        break;
    case TUI_KEY_DOWN:
        a->mp_sel = a->mp_n ? (a->mp_sel + 1) % (int)a->mp_n : 0;
        break;
    case TUI_KEY_PAGEUP:
        a->mp_sel = a->mp_sel > 10 ? a->mp_sel - 10 : 0;
        break;
    case TUI_KEY_PAGEDOWN:
        a->mp_sel = a->mp_n ? (a->mp_sel + 10 < (int)a->mp_n ? a->mp_sel + 10 : (int)a->mp_n - 1) : 0;
        break;
    case TUI_KEY_HOME:
    case TUI_KEY_CTRL_HOME:
        a->mp_sel = 0;
        break;
    case TUI_KEY_END:
    case TUI_KEY_CTRL_END:
        a->mp_sel = a->mp_n ? (int)a->mp_n - 1 : 0;
        break;
    case TUI_KEY_ENTER:
    case TUI_KEY_CTRL_S:
        if (k->kind == TUI_KEY_CTRL_S && a->mp_portal) {
            break;
        }
        picker_choose(a, k->kind == TUI_KEY_CTRL_S);
        break;
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C:
        picker_close(a);
        break;
    case TUI_KEY_BACKSPACE:
    case TUI_KEY_KILL_START:
    case TUI_KEY_DELETE_WORD:
        (void)tui_filter_edit(a->mp_filter, sizeof a->mp_filter, k); /* the keys every filter shares */
        filter_models(a);
        break;
    case TUI_KEY_CHAR:
        picker_type(a, k->text, strlen(k->text));
        break;
    case TUI_KEY_PASTE:
        if (k->paste) {
            picker_type(a, k->paste, k->paste_len);
        }
        break;
    default:
        break;
    }
}

/* HAY has NEEDLE in it, ignoring case. */
static int has_text(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        if (strncasecmp(hay, needle, n) == 0) {
            return 1;
        }
    }
    return n == 0;
}

/* /model NAME: one clear match switches at once (the one exact match among models with a key, else
 * among all; else the only model with a key whose name has NAME in it, else the only model that matches);
 * several open the picker on them, ranked; none opens it saying so. /model alone opens it. */
/* /model NAME for a profile's NAME: its model, and its key and thinking level. 1 when it was one. */
static int model_profile(app *a, const char *name) {
    char *data = strchr(name, '/') ? NULL : cl_ask("get_profiles", "", NULL, 0), path[96], *model = NULL, *cred = NULL, *level = NULL;
    int found = 0;
    for (int i = 0; data && i < 256 && !found; i++) {
        char *n;
        (void)snprintf(path, sizeof path, "$.profiles[%d].name", i);
        if (!(n = cl_get(data, path))) {
            break;
        }
        if (strcmp(n, name) == 0) {
            found = 1;
            (void)snprintf(path, sizeof path, "$.profiles[%d].model", i);
            model = cl_get(data, path);
            (void)snprintf(path, sizeof path, "$.profiles[%d].credential", i);
            cred = cl_get(data, path);
            (void)snprintf(path, sizeof path, "$.profiles[%d].thinking", i);
            level = cl_get(data, path);
        }
        free(n);
    }
    if (found && model) {
        const char *colon = cred ? strchr(cred, ':') : NULL;
        (void)snprintf(a->model, sizeof a->model, "%s", model);
        if (colon) {
            (void)snprintf(a->key_run_provider, sizeof a->key_run_provider, "%.*s", (int)(colon - cred), cred);
            (void)snprintf(a->key_run, sizeof a->key_run, "%s", colon + 1);
            (void)pic_cred_override(a->key_run_provider, a->key_run);
        }
        if (level && *level) {
            (void)snprintf(a->think_level, sizeof a->think_level, "%s", level);
        }
        a->key_seg_at = 0;
        notice(a, DIM, "profile %s: %s%s%s%s%s, from the next message", name, model, colon ? ", key " : "", colon ? colon + 1 : "",
               level && *level ? ", thinking " : "", level && *level ? level : "");
    }
    free(model);
    free(cred);
    free(level);
    free(data);
    return found;
}

/* The picker's matcher over ARG: the one model it names (an index, or -1), with the filter left
 * set to ARG and the rows ranked, so opening the picker shows what ARG matched. *COUNT is how many
 * models matched. A keyed model beats the rest, then any one match, then one usable. */
static int model_match(app *a, const char *arg, int *count) {
    int keyed = 0, any = 0, models = 0, keyed_at = -1, any_at = -1, only = -1, usable = 0, usable_at = -1;
    load_models_in(a, 1, 1);
    load_recent(a);
    picker_extras(a);
    (void)snprintf(a->mp_filter, sizeof a->mp_filter, "%s", arg);
    filter_models(a);
    for (size_t k = 0; k < a->mp_n; k++) {
        size_t i = a->mp_order[k];
        int r;
        if (a->mp_models[i][0] == '\x01') {
            continue;
        }
        models++;
        only = (int)i;
        if (a->mp_avail[i] && has_text(a->mp_models[i], a->mp_filter)) {
            usable++;
            usable_at = (int)i;
        }
        r = filter_rank(a, i, a->mp_filter);
        if (r == 0) {
            keyed++;
            keyed_at = (int)i;
        } else if (r == 3) {
            any++;
            any_at = (int)i;
        }
    }
    *count = models;
    return keyed == 1 ? keyed_at : keyed == 0 && any == 1 ? any_at : keyed + any == 0 && usable == 1 ? usable_at
                                                                   : models == 1 ? only : -1;
}

static void open_picker_filtered(app *a) {
    a->mp_portal = 0;
    memset(&a->mpv, 0, sizeof a->mpv);
    a->mp_remember = remember_model();
    a->mp_open = 1;
    (void)refresh_catalog(a);
}

static void model_command(app *a, const char *arg) {
    int models, pick;
    if (!*arg) {
        open_models(a, NULL);
        return;
    }
    if (model_profile(a, arg)) {
        return;
    }
    pick = model_match(a, arg, &models);
    if (pick >= 0) {
        a->mp_filter[0] = '\0';
        use_model(a, pick, 0);
        return;
    }
    open_picker_filtered(a);
}

/* --model WORD that is no provider/id and no listed model: the picker's matcher decides, so a word
 * that would have failed at the first message is settled now. One clear match that has the word in
 * its name is used for this run (nothing saved); otherwise the picker opens filtered by the word, and
 * says so when nothing matches. A provider/id is the person's own naming (a model the list does not
 * know may be right), and a bare claude- id is Anthropic's: both are left alone. */
static void launch_model(app *a) {
    int models, pick, listed = 0;
    if (!a->o->model_named || !a->model[0] || strchr(a->model, '/') || strncmp(a->model, "claude-", 7) == 0) {
        return;
    }
    load_models_in(a, 1, 1);
    for (int i = 0; i < a->nmodels; i++) {
        listed |= strcmp(a->mp_models[i], a->model) == 0;
    }
    if (listed) {
        return;
    }
    {
        char word[sizeof a->model];
        (void)snprintf(word, sizeof word, "%s", a->model);
        pick = model_match(a, word, &models);
        if (pick >= 0 && has_text(a->mp_models[pick], word)) {
            a->told_model = 1; /* main's note was about the word, not the model it matched */
            use_model(a, pick, USE_LAUNCH);
            a->mp_filter[0] = '\0';
            return;
        }
        notice(a, YELLOW, models ? "--model %s matches several models: pick one. Without one, %s is not a model and the first message will fail (/model chooses)"
                                 : "--model %s matches no model: the first message will fail unless you choose one (/model)", word, word);
        open_picker_filtered(a);
    }
}

/* ---- /model's "Add an endpoint": a name, a URL and an optional key ---------------
 * Asked as add_endpoint (endpoints.h), which saves it and fetches its list; a key goes to the
 * credential store under the endpoint's name, so a locked store is opened first, through the
 * login panel's passphrase field. Nothing here changes the model in use or the default. */

enum { EP_NONE, EP_NAME, EP_URL, EP_KEY, EP_USER, EP_PASS };

static void ep_clear(app *a) {
    pic_cred_wipe(a->ep_field, sizeof a->ep_field);
    a->ep_len = 0;
}

static void ep_end(app *a) {
    ep_clear(a);
    pic_cred_wipe(a->ep_key, sizeof a->ep_key);
    a->ep_user[0] = '\0';
    a->ep_basic = 0;
    a->ep = EP_NONE;
    a->ep_err[0] = '\0';
}

static void ep_begin(app *a) {
    ep_end(a);
    a->ep_name[0] = a->ep_url[0] = '\0';
    a->ep = EP_NAME;
}

/* Asks add_endpoint with what the form holds, then says what came of it. */
static void ep_save(app *a) {
    char err[512] = "", *n = cl_member("name", a->ep_name), *u = cl_member("url", a->ep_url),
         *k = a->ep_key[0] ? cl_member(a->ep_basic ? "password" : "key", a->ep_key) : NULL, *usr = a->ep_basic ? cl_member("user", a->ep_user) : NULL,
         *data, *fetch_err, *count;
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *members;
    sqlite3_str_appendf(t, "%s,%s%s%s%s%s", n ? n : "", u ? u : "", usr ? "," : "", usr ? usr : "", k ? "," : "", k ? k : "");
    members = sqlite3_str_finish(t);
    data = cl_ask("add_endpoint", members ? members : "", err, sizeof err);
    if (members) {
        pic_cred_wipe(members, strlen(members));
    }
    sqlite3_free(members);
    if (k) {
        pic_cred_wipe(k, strlen(k));
    }
    free(k);
    free(usr);
    free(n);
    free(u);
    pic_cred_wipe(a->ep_key, sizeof a->ep_key);
    a->ep = EP_NONE;
    draw(a);
    if (!data) {
        notice(a, RED, "pic: %s", err);
        return;
    }
    fetch_err = cl_get(data, "$.error");
    count = cl_get(data, "$.count");
    if (fetch_err) {
        notice(a, YELLOW, "Saved the endpoint %s, but its models could not be fetched: %s. Refresh endpoint models in /model tries again.",
               a->ep_name, fetch_err);
    } else {
        notice(a, DIM, "Saved the endpoint %s: %s model%s, in /model as %s/MODEL. pic has not checked that each one answers.",
               a->ep_name, count ? count : "0", count && strcmp(count, "1") == 0 ? "" : "s", a->ep_name);
    }
    free(fetch_err);
    free(count);
    free(data);
}

/* The key step's Enter: an empty field is no key; a key needs the store open first. */
static void ep_key_done(app *a) {
    char err[256] = "";
    int st, q;
    if (!a->ep_key[0]) {
        ep_save(a);
        return;
    }
    st = pic_cred_state();
    q = st == PIC_CRED_OPEN ? 0 : pic_cred_quiet(err, sizeof err);
    if (q < 0) {
        ep_end(a);
        draw(a);
        notice(a, RED, "pic: %s", err);
        return;
    }
    if (q == 0) {
        ep_save(a);
        return;
    }
    a->ep = EP_NONE; /* the key waits in ep_key while the passphrase is typed */
    login_hold(a, a->ep_name, AFTER_ENDPOINT, "", NULL, 0);
    a->lg = st == PIC_CRED_NEW ? LG_PASS_NEW : LG_PASS;
}

static void ep_submit(app *a) {
    char err[256] = "";
    a->ep_field[a->ep_len] = '\0';
    a->ep_err[0] = '\0';
    if (a->ep == EP_NAME) {
        if (!a->ep_len || a->ep_len >= sizeof a->ep_name) {
            (void)snprintf(a->ep_err, sizeof a->ep_err, "a short name, such as proxy: its models are NAME/MODEL");
            return;
        }
        memcpy(a->ep_name, a->ep_field, a->ep_len + 1);
        ep_clear(a);
        a->ep = EP_URL;
    } else if (a->ep == EP_URL) {
        if (!a->ep_len || a->ep_len >= sizeof a->ep_url) {
            (void)snprintf(a->ep_err, sizeof a->ep_err, "the server's base URL, such as http://127.0.0.1:8317/v1");
            return;
        }
        memcpy(a->ep_url, a->ep_field, a->ep_len + 1);
        ep_clear(a);
        a->ep = EP_KEY;
    } else if (a->ep == EP_KEY) {
        a->ep_len = pic_cred_trim(a->ep_field, a->ep_field, sizeof a->ep_field);
        if (a->ep_len && pic_cred_check("the key", a->ep_field, err, sizeof err) != 0) {
            (void)snprintf(a->ep_err, sizeof a->ep_err, "%s", err);
            return;
        }
        memcpy(a->ep_key, a->ep_field, a->ep_len + 1);
        ep_clear(a);
        ep_key_done(a);
    } else if (a->ep == EP_USER) {
        if (!a->ep_len || a->ep_len >= sizeof a->ep_user || memchr(a->ep_field, ':', a->ep_len)) {
            (void)snprintf(a->ep_err, sizeof a->ep_err, "the user: not empty, and no ':' in it");
            return;
        }
        memcpy(a->ep_user, a->ep_field, a->ep_len + 1);
        ep_clear(a);
        a->ep = EP_PASS;
    } else if (a->ep == EP_PASS) {
        if (!a->ep_len || pic_cred_check("the password", a->ep_field, err, sizeof err) != 0) {
            (void)snprintf(a->ep_err, sizeof a->ep_err, "%s", a->ep_len ? err : "the password: not empty");
            return;
        }
        memcpy(a->ep_key, a->ep_field, a->ep_len + 1);
        ep_clear(a);
        ep_key_done(a);
    }
}

static void ep_type(app *a, const char *text, size_t n) {
    for (size_t i = 0; i < n && a->ep_len + 1 < sizeof a->ep_field; i++) {
        if ((unsigned char)text[i] >= ' ' && text[i] != 0x7f) {
            a->ep_field[a->ep_len++] = text[i];
        }
    }
}

static void ep_key_in(app *a, const tui_key *k) {
    switch (k->kind) {
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C:
        ep_end(a);
        draw(a);
        notice(a, DIM, "No endpoint added.");
        break;
    case TUI_KEY_ENTER:
        ep_submit(a);
        break;
    case TUI_KEY_TAB: /* at an empty key: sign in with a user and password instead */
        if (a->ep == EP_KEY && a->ep_len == 0) {
            a->ep_basic = 1;
            a->ep = EP_USER;
            a->ep_err[0] = '\0';
        }
        break;
    case TUI_KEY_BACKSPACE:
        while (a->ep_len > 0 && ((unsigned char)a->ep_field[a->ep_len - 1] & 0xC0) == 0x80) {
            a->ep_len--;
        }
        if (a->ep_len > 0) {
            a->ep_len--;
        }
        break;
    case TUI_KEY_CHAR:
        ep_type(a, k->text, strlen(k->text));
        break;
    case TUI_KEY_PASTE:
        if (k->paste) {
            ep_type(a, k->paste, k->paste_len);
        }
        break;
    default:
        break;
    }
}

static void ep_lines(app *a, tui_lines *tail) {
    char line[1400];
    add_fit(tail, BOLD, "Add an endpoint  (an OpenAI-compatible server; its models join /model)", a->cols);
    if (a->ep > EP_NAME) {
        (void)snprintf(line, sizeof line, "Name: %s", a->ep_name);
        add_fit(tail, DIM, line, a->cols);
    }
    if (a->ep > EP_URL) {
        (void)snprintf(line, sizeof line, "URL: %s", a->ep_url);
        add_fit(tail, DIM, line, a->cols);
    }
    if (a->ep == EP_PASS) {
        (void)snprintf(line, sizeof line, "User: %s", a->ep_user);
        add_fit(tail, DIM, line, a->cols);
    }
    if (a->ep == EP_KEY || a->ep == EP_PASS) {
        char dots[3 * 48 + 1] = "";
        size_t shown = 0;
        for (size_t i = 0; i < a->ep_len && shown < 48; i++) {
            if (((unsigned char)a->ep_field[i] & 0xC0) != 0x80) {
                memcpy(dots + 3 * shown++, "\xe2\x80\xa2", 3);
            }
        }
        dots[3 * shown] = '\0';
        (void)snprintf(line, sizeof line, a->ep == EP_PASS ? "Password: %s" : "API key (Enter for none, Tab for a user and password): %s", dots);
    } else {
        (void)snprintf(line, sizeof line, "%s %.*s",
                       a->ep == EP_NAME ? "Name (its models are NAME/MODEL):" : a->ep == EP_USER ? "User:" : "URL:",
                       (int)a->ep_len, a->ep_field);
    }
    add_fit(tail, "", line, a->cols);
    if (a->ep_err[0]) {
        add_fit(tail, RED, a->ep_err, a->cols);
    }
    add_fit(tail, DIM,
            a->ep == EP_NAME  ? "enter: next \xc2\xb7 esc: cancel \xc2\xb7 a-z, 0-9, - _ . ; not a provider pic has"
            : a->ep == EP_USER ? "enter: next \xc2\xb7 esc: cancel \xc2\xb7 sent as HTTP Basic with the password; no ':' in the user"
            : a->ep == EP_URL ? "enter: next \xc2\xb7 esc: cancel \xc2\xb7 the base, such as http://127.0.0.1:8317/v1; pic fetches URL/models"
                              : "enter: save and fetch its models \xc2\xb7 esc: cancel \xc2\xb7 the key is sealed in ~/.pic/pic.sqlite",
            a->cols);
}

/* "Refresh endpoint models": each saved endpoint's list fetched again, the picker reloaded. */
static void ep_refresh(app *a) {
    char err[512] = "", *data = cl_ask("refresh_endpoints", "", err, sizeof err);
    char *rows = data ? cl_sql("SELECT group_concat(json_extract(value, '$.name') || ': ' ||"
                               " coalesce('the list it had is kept: ' || json_extract(value, '$.error'),"
                               " json_extract(value, '$.count') || ' models'), '; ')"
                               " FROM json_each(?1, '$.endpoints')",
                               data, NULL)
                      : NULL;
    char *failed = data ? cl_sql("SELECT 1 FROM json_each(?1, '$.endpoints') WHERE json_extract(value, '$.error') IS NOT NULL",
                                 data, NULL)
                        : NULL;
    if (!data) {
        notice(a, RED, "pic: %s", err);
    } else {
        notice(a, failed ? YELLOW : DIM, "Endpoints refreshed: %s", rows ? rows : "none saved");
    }
    free(rows);
    free(failed);
    free(data);
    if (a->mp_open && !a->mp_portal) {
        load_models_in(a, 1, 1);
        picker_extras(a);
        filter_models(a);
    }
}

/* ---- overlays: lists that take the keys until chosen or closed ------------- */

static void ov_free(app *a) {
    int was_ask = a->ov == OV_ASK || a->ov == OV_APPROVE;
    for (int i = 0; i < a->ov_n; i++) {
        free(a->ov_label[i]);
        free(a->ov_id[i]);
    }
    free(a->ov_label);
    free(a->ov_id);
    free(a->ov_on);
    free(a->ov_order);
    free(a->ov_data);
    free(a->ov_dest);
    a->ov_dest = NULL;
    a->ov_label = a->ov_id = NULL;
    a->ov_on = NULL;
    a->ov_order = NULL;
    a->ov_data = NULL;
    a->ov_n = a->ov_sel = a->ov = 0;
    a->ov_m = 0;
    a->ov_filter[0] = '\0';
    if (was_ask) {
        if (a->working || (a->pt.on && strcmp(a->pt.state, "running") == 0)) {
            term_status_set(a, "working", NULL, NULL);
        } else if (!a->prog_done_shown) {
            term_status_set(a, "idle", NULL, NULL);
        }
    }
}

static void ov_open(app *a, int kind, const char *title, const char *hint) {
    ov_free(a);
    a->ov = kind;
    (void)snprintf(a->ov_title, sizeof a->ov_title, "%s", title);
    (void)snprintf(a->ov_hint, sizeof a->ov_hint, "%s", hint);
}

static void ov_add(app *a, const char *label, const char *id, int on) {
    char **l = realloc(a->ov_label, ((size_t)a->ov_n + 1) * sizeof *l), **d;
    unsigned char *o;
    if (l) {
        a->ov_label = l;
    }
    d = realloc(a->ov_id, ((size_t)a->ov_n + 1) * sizeof *d);
    if (d) {
        a->ov_id = d;
    }
    o = realloc(a->ov_on, (size_t)a->ov_n + 1);
    if (o) {
        a->ov_on = o;
    }
    if (!l || !d || !o) {
        return;
    }
    a->ov_label[a->ov_n] = strdup(label);
    a->ov_id[a->ov_n] = strdup(id);
    a->ov_on[a->ov_n] = (unsigned char)(on != 0);
    a->ov_n++;
}

static int ov_filterable(const app *a) {
    return a->ov == OV_SCOPED || a->ov == OV_TREE || a->ov == OV_LOGIN_PROVIDER || (a->ov == OV_ASK && strcmp(a->ask_kind, "confirm") != 0);
}

/* The rows that match the filter, best first (all, in order, with none). */
static void ov_refilter(app *a) {
    free(a->ov_order);
    a->ov_order = malloc(((size_t)a->ov_n + 1) * sizeof *a->ov_order);
    a->ov_m = a->ov_order ? tui_fuzzy_filter(a->ov_filter, (const char *const *)a->ov_label, (size_t)a->ov_n, a->ov_order) : 0;
    a->ov_sel = a->ov_m && (size_t)a->ov_sel < a->ov_m ? a->ov_sel : 0;
}

/* The workspace as trust keys it: its real path. */
static const char *trust_path(const app *a, char *out) {
    return realpath(a->o->workspace, out) ? out : a->o->workspace;
}

/* ---- Pi's themes and keybindings -------------------------------------- */

static const char *home_dir(void) {
    const char *h = getenv("HOME");
    return h && *h ? h : NULL;
}

/* Problems found loading themes or keybindings: kept as lines of text, shown by warn_flush (at start, once
 * the header is; on /reload, at once). */
static void warn_add(app *a, const char *lines) {
    size_t old = a->startup_warn ? strlen(a->startup_warn) : 0, add = lines ? strlen(lines) : 0;
    char *g;
    if (!add) {
        return;
    }
    if ((g = realloc(a->startup_warn, old + add + 1))) {
        memcpy(g + old, lines, add + 1);
        a->startup_warn = g;
    }
}

static void warn_flush(app *a) {
    char *w = a->startup_warn, *nl;
    a->startup_warn = NULL;
    for (char *line = w; line && *line; line = nl ? nl + 1 : NULL) {
        nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        notice(a, YELLOW, "%s", line);
    }
    free(w);
}

/* The theme setting in effect: --theme for this run, else the saved one; malloc'd, NULL when unset. */
static char *theme_setting(const app *a) {
    return a->theme_cli[0] ? strdup(a->theme_cli) : cl_setting("theme");
}

static int app_rgb_eq(tui_rgb a, tui_rgb b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

static int app_palette_eq(const tui_term_palette *a, const tui_term_palette *b) {
    if (a->has_fg != b->has_fg || a->has_bg != b->has_bg || a->ansi_mask != b->ansi_mask) {
        return 0;
    }
    if (a->has_fg && !app_rgb_eq(a->fg, b->fg)) {
        return 0;
    }
    if (a->has_bg && !app_rgb_eq(a->bg, b->bg)) {
        return 0;
    }
    for (int i = 0; i < 16; i++) {
        if ((a->ansi_mask & (1u << (unsigned)i)) && !app_rgb_eq(a->ansi[i], b->ansi[i])) {
            return 0;
        }
    }
    return 1;
}

/* Rebuilds the generated system theme when the terminal's probed palette changes. Returns 1 when it did. */
static int system_theme_refresh(app *a) {
    const tui_term_replies *r = tui_keys_replies(a->keys);
    tui_theme gen;
    if (app_palette_eq(&a->last_palette, &r->palette)) {
        return 0;
    }
    a->last_palette = r->palette;
    if (tui_theme_from_palette(&r->palette, &gen) == 0) {
        a->system_theme = gen;
        a->has_system_theme = 1;
        return 1;
    }
    if (a->has_system_theme) {
        a->has_system_theme = 0;
        return 1;
    }
    return 0;
}

/* Makes the theme a setting names (see tui_theme_setting_name) the current one. A name nobody defines falls
 * back to the system theme, with a warning. */
static void theme_use(app *a, const char *setting) {
    char name[64];
    const tui_theme *t;
    if (tui_theme_setting_is_system(setting) && a->has_system_theme) {
        tui_theme_use(&a->system_theme, tui_terminal_truecolor());
        return;
    }
    (void)tui_theme_setting_name(setting, tui_terminal_light(NULL), name, sizeof name);
    if (!(t = tui_themeset_find(&a->themes, name))) {
        char msg[160];
        (void)snprintf(msg, sizeof msg, "Theme \"%s\" not found; using the system theme\n", name);
        warn_add(a, msg);
        if (a->has_system_theme) {
            tui_theme_use(&a->system_theme, tui_terminal_truecolor());
            return;
        }
        (void)tui_theme_setting_name("system", tui_terminal_light(NULL), name, sizeof name);
        t = tui_themeset_find(&a->themes, name);
    }
    if (t) {
        tui_theme_use(t, tui_terminal_truecolor());
    }
}

/* (Re)reads the theme files (the user's, and the workspace's when it is trusted) and applies the setting. */
static void themes_load(app *a) {
    char real[PATH_MAX], *w = NULL, *set;
    tui_themeset_free(&a->themes);
    if (tui_themeset_load(&a->themes, a->o->no_themes ? NULL : home_dir(),
                          a->o->no_themes ? NULL : a->o->workspace,
                          a->o->no_themes ? 0 : cl_trust_effective(trust_path(a, real)) == 1, &w) != 0) {
        warn_add(a, "could not read the themes\n");
    }
    warn_add(a, w);
    free(w);
    set = theme_setting(a);
    theme_use(a, set);
    free(set);
}

static int term_is_rex(void) {
    const char *tp = getenv("TERM_PROGRAM");
    return tp && (strcmp(tp, "rex") == 0 || strcmp(tp, "Rex") == 0 || strcmp(tp, "REX") == 0);
}

static void prog_status_detect(app *a, const tui_term_replies *r) {
    if (!a->prog_status_on && (r->program_status == 1 || (r->program_status != 0 && term_is_rex()))) {
        a->prog_status_on = 1;
        term_status_restore(a);
    }
}

/* The probe (TUI_TERM_PROBE), once raw mode is on, and a short wait for its answers before anything is
 * drawn, so the first frame already has the terminal's light or dark theme. A terminal that answers
 * nothing costs PROBE_WAIT_MS; answers that come later, within PROBE_WINDOW_MS, still apply. */
/* What the terminal said about grapheme clustering and the kitty keyboard protocol is acted on at once. */
static void modes_apply(const tui_term_replies *r) {
    if (r->cluster >= 0) {
        tui_term_clusters(r->cluster);
    }
    if (r->kitty >= 0) {
        tui_term_kitty(1);
    }
}

#define PROBE_WAIT_MS 150
#define PROBE_WINDOW_MS 1000
static void probe_start(app *a) {
    static const char q[] = TUI_TERM_PROBE;
    const char *term = getenv("TERM");
    const tui_term_replies *r = tui_keys_replies(a->keys);
    long until;
    if ((term && strcmp(term, "dumb") == 0) || write(STDOUT_FILENO, q, sizeof q - 1) != (ssize_t)(sizeof q - 1)) {
        return;
    }
    tui_keys_expect(a->keys, 1);
    a->probe_until = now_ms() + PROBE_WINDOW_MS;
    until = now_ms() + PROBE_WAIT_MS;
    while (!r->da1) {
        struct pollfd p = {STDIN_FILENO, POLLIN, 0};
        char buf[1024];
        long left = until - now_ms();
        ssize_t got;
        if (left <= 0) {
            break;
        }
        if (poll(&p, 1, (int)left) <= 0) {
            continue;
        }
        if ((got = read(STDIN_FILENO, buf, sizeof buf)) <= 0) {
            break;
        }
        tui_keys_feed(a->keys, buf, (size_t)got); /* keys typed meanwhile stay queued for the loop */
    }
    if (r->light >= 0) {
        tui_terminal_light_set(r->light);
    }
    (void)system_theme_refresh(a);
    if (r->da1) {
        a->probe_until = 0;
    }
    a->reply_seq = r->seq;
    a->focus_in = r->focus_in;
    tui_term_alt_scroll_was(r->alt_scroll);
    modes_apply(r);
    prog_status_detect(a, r);
}

/* After the decoder took in replies: a background or palette answer that changes a terminal-following
 * theme (system, or a light/dark pair) reapplies it and redraws; the reply window closes on DA1 or its
 * timeout. */
static void replies_apply(app *a) {
    const tui_term_replies *r = tui_keys_replies(a->keys);
    if (a->probe_until && (r->da1 || now_ms() >= a->probe_until)) {
        tui_keys_expect(a->keys, 0);
        a->probe_until = 0;
    }
    if (r->seq == a->reply_seq) {
        return;
    }
    a->reply_seq = r->seq;
    tui_term_alt_scroll_was(r->alt_scroll);
    {
        int was = tui_width_clusters_on();
        modes_apply(r);
        if (was != tui_width_clusters_on()) { /* a late 2027 answer: every width measured so far is stale */
            redraw_transcript(a);
            tui_render_invalidate(a->r);
        }
    }
    if (r->focus_in != a->focus_in) { /* back from the terminal's menu, a browser, another split */
        a->focus_in = r->focus_in;
        mouse_take_back(a);
        if (a->prog_done_shown && !a->working && !(a->pt.on && strcmp(a->pt.state, "running") == 0)) {
            term_status_set(a, "idle", NULL, NULL);
        }
    }
    prog_status_detect(a, r);
    {
        int light_changed = r->light >= 0 && r->light != tui_terminal_light(NULL);
        int pal_changed = system_theme_refresh(a);
        if (light_changed || pal_changed) {
            char *set = theme_setting(a);
            int reapply = 0;
            if (light_changed) {
                char before[64], after[64];
                (void)tui_theme_setting_name(set, tui_terminal_light(NULL), before, sizeof before);
                tui_terminal_light_set(r->light);
                (void)tui_theme_setting_name(set, r->light, after, sizeof after);
                if (strcmp(before, after) != 0) {
                    reapply = 1;
                }
            }
            if (pal_changed && tui_theme_setting_is_system(set)) {
                reapply = 1;
            }
            if (reapply && a->ov != OV_THEME) {
                theme_use(a, set);
                redraw_transcript(a);
                tui_render_invalidate(a->r);
            }
            free(set);
        }
    }
}

/* A turn ended (or asks for input) and pic waits for the user: tell the terminal
 * (tui_term_done_signal), unless the notifyWhenDone setting is false. */
static void done_signal_for(app *a, long started_ms, const char *what) {
    char *set = cl_setting("notifyWhenDone"), out[160];
    int off = set && strcmp(set, "false") == 0;
    size_t n;
    free(set);
    if (off) {
        return;
    }
    n = tui_term_done_signal(out, sizeof out, tui_keys_replies(a->keys)->focus,
                             started_ms > 0 ? now_ms() - started_ms : 0, what);
    if (n && write(STDOUT_FILENO, out, n) < 0) {
        /* a notification is a courtesy */
    }
}

static void done_signal(app *a) {
    done_signal_for(a, a->turn_t0, a->done_kind == 2 ? "request failed" : "reply ready");
}

/* The first key an action is bound to as Pi's search box shows it ("Shift+Enter", "Option+x" on a Mac), or "Unbound". */
static void key_label(const char *action, const tui_keymap *km, char *out, size_t cap) {
    char keys[160];
    size_t n = 0;
    keys[0] = '\0';
    tui_keymap_keys(km, (size_t)tui_keymap_find(action), keys, sizeof keys);
    keys[strcspn(keys, ",")] = '\0';
    if (!keys[0]) {
        (void)snprintf(out, cap, "Unbound");
        return;
    }
    for (const char *p = keys; *p && n + 8 < cap;) {
        size_t len = strcspn(p, "+");
        char part[24];
        (void)snprintf(part, sizeof part, "%.*s", (int)len, p);
#ifdef __APPLE__
        if (strcmp(part, "alt") == 0) {
            (void)snprintf(part, sizeof part, "option");
        }
#endif
        part[0] = (char)toupper((unsigned char)part[0]);
        n += (size_t)snprintf(out + n, cap - n, "%s%s", n ? "+" : "", part);
        p += len + (p[len] == '+' ? 1 : 0);
    }
}

/* (Re)reads ~/.pic/keybindings.json over Pi's defaults. */
static void keys_load(app *a) {
    char path[1024], *text = NULL, *w = NULL, letters[40];
    size_t len = 0;
    const char *h = home_dir();
    if (!a->km && !(a->km = tui_keymap_new())) {
        return;
    }
    if (h && snprintf(path, sizeof path, "%s/.pic/keybindings.json", h) < (int)sizeof path) {
        errno = 0;
        text = pic_input_read(path, 1u << 20, 0, &len, NULL);
        if (!text && errno != ENOENT) {
            warn_add(a, "~/.pic/keybindings.json could not be read; using the default keybindings\n");
        }
    }
    (void)tui_keymap_load(a->km, text, len, "~/.pic/keybindings.json", &w);
    warn_add(a, w);
    free(text);
    free(w);
    tui_keymap_alt_letters(a->km, letters);
    tui_keys_alt_letters(a->keys, letters);
    {
        char prev[32], next[32];
        key_label("tui.altScreen.searchPrevious", a->km, prev, sizeof prev);
        key_label("tui.altScreen.searchNext", a->km, next, sizeof next);
        tui_render_search_keys(a->r, prev, next);
    }
}

typedef struct {
    char **p;
    size_t n;
} patterns;

static int add_pattern(void *ctx, const char *pattern) {
    patterns *l = ctx;
    char **g = realloc(l->p, (l->n + 1) * sizeof *g);
    if (g) {
        l->p = g;
        l->p[l->n++] = strdup(pattern);
    }
    return 0;
}

static void patterns_free(patterns *l) {
    for (size_t i = 0; i < l->n; i++) {
        free(l->p[i]);
    }
    free(l->p);
}

/* Whether PATTERN (a model, or with * and ?) names MODEL ("provider/id"); a
 * bare id matches in any provider. Case does not matter. */
static int scope_matches(const char *pattern, const char *model) {
    char p[256], m[256];
    const char *slash = strchr(model, '/');
    size_t i;
    for (i = 0; pattern[i] && i + 1 < sizeof p; i++) {
        p[i] = (char)tolower((unsigned char)pattern[i]);
    }
    p[i] = '\0';
    for (i = 0; model[i] && i + 1 < sizeof m; i++) {
        m[i] = (char)tolower((unsigned char)model[i]);
    }
    m[i] = '\0';
    return fnmatch(p, m, 0) == 0 || (slash && !strchr(p, '/') && fnmatch(p, m + (slash - model) + 1, 0) == 0);
}

/* A setting's value in effect, as the settings list has it (an unset or disallowed one is its default);
 * malloc'd, NULL when the list has no such row. */
static char *cl_effective(const char *id) {
    return cl_field("get_settings", "setting", id, "$.settings[0].value");
}

/* Applies the fullscreen settings to the renderer and the input. */
static void fs_apply(app *a) {
    char *bar = cl_effective("fullscreenScrollbar"), *out = cl_effective("fullscreenExitOutput"),
         *copy = cl_effective("fullscreenCopyOnSelect"), *wheel = cl_effective("fullscreenWheelScrollLines");
    int accelerate = 1;
#ifdef __APPLE__
    /* Pi's terminalAcceleratesWheel: local macOS terminals already do it */
    accelerate = getenv("SSH_CONNECTION") || getenv("SSH_CLIENT") || getenv("SSH_TTY");
#endif
    char *links = cl_effective("hyperlinks");
    tui_render_options(a->r, tui_scrollbar_mode(bar), !out || strcmp(out, "transcript") == 0);
    a->copy_on_select = !copy || strcmp(copy, "false") != 0;
    a->links = tui_hyperlinks_supported(links);
    tui_links_set(a->links != TUI_LINKS_OFF, a->o->workspace);
    tui_render_hide_links(a->r, a->links == TUI_LINKS_TEXT);
    free(links);
    tui_wheel_init(&a->wheel, tui_wheel_lines(wheel), accelerate);
    free(bar);
    free(out);
    free(copy);
    free(wheel);
}

/* The theme picker: moving over a row previews that theme at once; enter keeps it (saved as the `theme`
 * setting), esc puts the earlier one back. */
static void theme_open(app *a) {
    char *cur = theme_setting(a);
    ov_open(a, OV_THEME, "Theme  (up/down: preview \xc2\xb7 enter: choose \xc2\xb7 esc: cancel)",
            "system derives from the terminal's palette (or dark/light); themes are read from ~/.pic/themes (and, in a trusted workspace, .pic/themes).");
    (void)snprintf(a->theme_prev, sizeof a->theme_prev, "%s", cur && *cur ? cur : "system");
    ov_add(a, "system (terminal palette, or dark/light)", "system", 0);
    ov_add(a, "light/dark (automatic)", "light/dark", 0);
    for (size_t i = 0; i < a->themes.n; i++) {
        char label[160];
        (void)snprintf(label, sizeof label, "%s%s", a->themes.t[i].name, a->themes.t[i].path[0] ? "  (custom)" : "");
        ov_add(a, label, a->themes.t[i].name, 0);
    }
    ov_refilter(a);
    for (int i = 0; i < a->ov_n; i++) {
        if (strcmp(a->ov_id[i], a->theme_prev) == 0) {
            a->ov_sel = i;
        }
    }
    free(cur);
}

static void theme_preview(app *a) {
    if (a->ov == OV_THEME && a->ov_m) {
        theme_use(a, a->ov_id[a->ov_order[a->ov_sel]]);
    }
}

static void scoped_open(app *a) {
    patterns pl = {NULL, 0};
    load_models(a);
    ov_open(a, OV_SCOPED, "Scoped models for Ctrl+P  (type to filter \xc2\xb7 enter: toggle \xc2\xb7 ctrl+s: save \xc2\xb7 esc)",
            "With none chosen, Ctrl+P cycles every model that has a key.");
    (void)cl_scoped_each(add_pattern, &pl);
    for (int i = 0; i < a->nmodels; i++) {
        const char *m = a->mp_models[i], *slash = strchr(m, '/');
        char label[320], provider[64];
        int on = 0;
        for (size_t j = 0; j < pl.n; j++) {
            on |= scope_matches(pl.p[j], m);
        }
        (void)snprintf(provider, sizeof provider, "%.*s", slash ? (int)(slash - m) : 0, m);
        (void)snprintf(label, sizeof label, "%s  [%s]", slash ? slash + 1 : m, provider);
        ov_add(a, label, m, on);
    }
    patterns_free(&pl);
    ov_refilter(a);
}

static void scoped_save(app *a) {
    const char **list = malloc(((size_t)a->ov_n + 1) * sizeof *list);
    size_t n = 0;
    for (int i = 0; list && i < a->ov_n; i++) {
        if (a->ov_on[i]) {
            list[n++] = a->ov_id[i];
        }
    }
    /* Everything or nothing chosen is no scope at all. */
    if (list && cl_scoped_set(list, n == (size_t)a->ov_n ? 0 : n) == 0) {
        if (n == 0 || n == (size_t)a->ov_n) {
            notice(a, DIM, "no scope: Ctrl+P cycles every model with a key");
        } else {
            notice(a, DIM, "Ctrl+P cycles %zu models", n);
        }
    } else {
        notice(a, RED, "could not save the scoped models");
    }
    free(list);
    ov_free(a);
}

static void thinking_open(app *a) {
    ensure_level(a);
    if (a->nlvl <= 1) {
        notice(a, DIM, "%s does not support thinking levels", a->model);
        return;
    }
    ov_open(a, OV_THINKING, "Thinking level  (up/down \xc2\xb7 enter: use \xc2\xb7 esc)", "For this session; /settings sets the default.");
    for (int i = 0; i < a->nlvl; i++) {
        ov_add(a, a->lvls[i], a->lvls[i], strcmp(a->lvls[i], a->level) == 0);
    }
    ov_refilter(a);
    for (int i = 0; i < a->nlvl; i++) {
        a->ov_sel = a->ov_on[i] ? i : a->ov_sel;
    }
}

/* /tree, the request ending at entry SELECT chosen (NULL: the newest on
 * the path), as Pi re-shows it after "Summarize branch?" is left. */
static void tree_open(app *a, const char *select, int keep_mode) {
    char *out = NULL, title[160];
    int active = 0, all_entries;
    const char *mode, *tag;
    if (!keep_mode) {
        char *def = cl_effective("treeFilterMode");
        (void)snprintf(a->tree_filter, sizeof a->tree_filter, "%s", def && *def ? def : "default");
        free(def);
    }
    mode = a->tree_filter[0] ? a->tree_filter : "default";
    all_entries = strcmp(mode, "default") != 0;
    {
        const char *args_def[] = {"tree", "--json", a->conversation, NULL};
        const char *args_all[] = {"tree", "--json", "--all", a->conversation, NULL};
        if (run_sync(a, all_entries ? args_all : args_def, &out) != 0 || !out || !*out) {
            free(out);
            notice(a, DIM, "no conversation tree yet");
            return;
        }
    }
    tag = strcmp(mode, "no-tools") == 0       ? " [no-tools]"
          : strcmp(mode, "user-only") == 0  ? " [user]"
          : strcmp(mode, "labeled-only") == 0 ? " [labeled]"
          : strcmp(mode, "all") == 0        ? " [all]"
                                            : "";
    (void)snprintf(title, sizeof title,
                   "Conversation tree%s  (type to filter \xc2\xb7 ^O: view \xc2\xb7 enter: continue from there \xc2\xb7 esc)", tag);
    ov_open(a, OV_TREE, title,
            "\xe2\x80\xa2 is the path you are on; indented rows are branches; [id] is a conversation that ends there.");
    for (char *line = out, *nl; *line; line = nl ? nl + 1 : line + strlen(line)) {
        char *end, *indent, *act, *said, *sessions, *kind = NULL, *bash = NULL, label[512], id[160];
        int n, keep = 1;
        nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        if (all_entries) {
            kind = jget(a, line, "$.kind");
            bash = jget(a, line, "$.bash");
            if (strcmp(mode, "labeled-only") == 0) {
                keep = 0;
            } else if (strcmp(mode, "user-only") == 0) {
                keep = kind && strcmp(kind, "user") == 0 && (!bash || strcmp(bash, "1") != 0);
            } else if (strcmp(mode, "no-tools") == 0) {
                keep = !kind || strcmp(kind, "tool_result") != 0;
            }
        }
        end = keep ? jget(a, line, "$.end") : NULL;
        indent = keep ? jget(a, line, "$.indent") : NULL;
        act = keep ? jget(a, line, "$.active") : NULL;
        said = keep ? jget(a, line, "$.text") : NULL;
        sessions = keep ? jget(a, line, "$.sessions") : NULL;
        if (keep && end && said) {
            int depth = indent ? atoi(indent) : 0;
            size_t first = strcspn(said, "\n");
            n = snprintf(label, sizeof label, "%*s%s %.*s", depth * 2 > 20 ? 20 : depth * 2, "",
                         act && strcmp(act, "1") == 0 ? "\xe2\x80\xa2" : " ", (int)(first > 100 ? 100 : first), said);
            if (sessions && n > 0 && (size_t)n < sizeof label) {
                (void)snprintf(label + n, sizeof label - (size_t)n, "  [%s]", sessions);
            }
            (void)snprintf(id, sizeof id, "%s %s", end, sessions ? sessions : "");
            ov_add(a, label, id, 0);
            if (select ? strcmp(end, select) == 0 : act && strcmp(act, "1") == 0) {
                active = a->ov_n - 1;
            }
        }
        free(kind);
        free(bash);
        free(end);
        free(indent);
        free(act);
        free(said);
        free(sessions);
        if (!nl) {
            break;
        }
    }
    free(out);
    ov_refilter(a);
    a->ov_sel = active < (int)a->ov_m ? active : 0;
}

/* Pi's "Summarize branch?" after a /tree choice. */
static void summary_open(app *a) {
    ov_open(a, OV_SUMMARY, "Summarize branch?  (up/down \xc2\xb7 enter \xc2\xb7 esc: back to the tree)",
            "A summary of the branch you leave goes into the conversation you continue.");
    ov_add(a, "No summary", "none", 0);
    ov_add(a, "Summarize", "summarize", 0);
    ov_add(a, "Summarize with custom prompt", "custom", 0);
    ov_refilter(a);
    a->ov_sel = 0;
}

/* Continues from the chosen request: without a summary, in the conversation
 * that already ends there or a new fork of this one (Pi's /tree switches the
 * leaf; pic's conversations are paths, so the fork is the new leaf); with
 * one, in a new conversation that starts with the summary of the branch
 * left (pic fork --summarize, Pi's branchWithSummary). */
static void tree_go(app *a, int summarize, const char *instructions) {
    const char *args[10];
    char *out = NULL;
    int n = 0;
    if (!summarize && a->branch_sess[0]) {
        resume(a, a->branch_sess);
        return;
    }
    args[n++] = "fork";
    args[n++] = a->conversation;
    args[n++] = "--at";
    args[n++] = a->branch_at;
    if (summarize) {
        args[n++] = "--summarize";
        if (instructions && *instructions) {
            args[n++] = "--instructions";
            args[n++] = instructions;
        }
        notice(a, DIM, "Summarizing branch...");
        draw(a);
    }
    args[n] = NULL;
    if (run_sync(a, args, &out) == 0 && out) {
        out[strcspn(out, "\n")] = '\0';
        notice(a, DIM, "\xe2\x94\x80 branched: now in %s \xe2\x94\x80", out);
        resume(a, out);
    }
    free(out);
}

/* /fork with no argument: Pi's "Fork from Message" (user-message-selector.ts):
 * the earlier user messages, oldest first, the newest selected, two lines
 * each. Each row's id is the entry before that message ("0": none) and the
 * message's text, which goes back into the editor after the fork. */
static void fork_open(app *a) {
    const char *args[] = {"log", "--json", a->conversation, NULL};
    char *out = NULL, prev[32] = "0";
    if (run_sync(a, args, &out) != 0 || !out) {
        free(out);
        return;
    }
    ov_open(a, OV_FORK, "Fork from Message  (up/down \xc2\xb7 enter: fork \xc2\xb7 esc)",
            "Select a user message to copy the active path up to that point into a new session");
    for (char *line = out, *nl; *line; line = nl ? nl + 1 : line + strlen(line)) {
        char *kind, *seq, *text, *cmd;
        nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        kind = jget(a, line, "$.kind");
        seq = jget(a, line, "$.seq");
        text = jget(a, line, "$.text");
        cmd = jget(a, line, "$.bash.command");
        if (kind && strcmp(kind, "user") == 0 && !cmd && text) {
            size_t n = strlen(text), plen = strlen(prev);
            char *row = malloc(plen + n + 2), *one = strdup(text);
            if (row && one) {
                for (char *c = one; *c; c++) {
                    *c = *c == '\n' ? ' ' : *c;
                }
                (void)snprintf(row, plen + n + 2, "%s %s", prev, text);
                ov_add(a, one, row, 0);
            }
            free(row);
            free(one);
        }
        if (seq) {
            (void)snprintf(prev, sizeof prev, "%s", seq);
        }
        free(kind);
        free(seq);
        free(text);
        free(cmd);
        if (!nl) {
            break;
        }
    }
    free(out);
    if (!a->ov_n) {
        ov_free(a);
        notice(a, DIM, "No messages to fork from");
        return;
    }
    ov_refilter(a);
    a->ov_sel = (int)a->ov_m - 1;
}

/* Enter in the picker: a new conversation with the path before that message
 * (none: an empty one), its text in the editor (Pi: runtimeHost.fork). */
static void fork_go(app *a) {
    char *row = strdup(a->ov_id[a->ov_order[a->ov_sel]]), *text, *out = NULL;
    if (!row) {
        return;
    }
    ov_free(a);
    text = strchr(row, ' ');
    *text++ = '\0';
    if (strcmp(row, "0") == 0) {
        if (!a->working) {
            hook_end(a, "other");
        }
        a->conversation[0] = a->name[0] = a->pending_name[0] = a->conv_title[0] = a->unfinished[0] = '\0';
        a->ag.hud_n = a->ag.running = a->ag.perm = 0;
        notice(a, DIM, "\xe2\x94\x80 forked: a new conversation \xe2\x94\x80");
    } else {
        const char *args[] = {"fork", a->conversation, "--at", row, NULL};
        if (run_sync(a, args, &out) != 0 || !out) {
            free(out);
            free(row);
            return;
        }
        out[strcspn(out, "\n")] = '\0';
        notice(a, DIM, "\xe2\x94\x80 forked: now in %s \xe2\x94\x80", out);
        resume(a, out);
        free(out);
    }
    tui_editor_set(a->ed, text);
    free(row);
}

/* /rewind (Claude Code's, Esc Esc): this conversation's messages, newest
 * first, each with how many files write and edit changed after it; then
 * what to restore; then `pic rewind`, which refuses files changed since pic
 * wrote them and does nothing until the rest is confirmed. */
static void rewind_open(app *a) {
    const char *args[] = {"rewind", a->conversation, "--list", NULL};
    char *out = NULL;
    if (a->working) {
        notice(a, YELLOW, "a reply is running: stop it (esc) before rewinding");
        return;
    }
    if (run_sync(a, args, &out) != 0 || !out) {
        free(out);
        return;
    }
    ov_open(a, OV_REWIND, "Rewind  (up/down \xc2\xb7 enter: choose what to restore \xc2\xb7 esc)",
            "Go back to before a message. Changes made by bash or outside pic are not tracked.");
    for (char *line = out, *nl; *line; line = nl ? nl + 1 : line + strlen(line)) {
        char *seq, *text, label[512];
        long long files;
        nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        seq = jget(a, line, "$.entry");
        text = jget(a, line, "$.text");
        files = jnum(a, line, "$.files");
        if (seq && text) {
            for (char *c = text; *c; c++) {
                *c = *c == '\n' ? ' ' : *c;
            }
            if (files) {
                (void)snprintf(label, sizeof label, "%.440s  (%lld file%s changed after)", text, files, files == 1 ? "" : "s");
            } else {
                (void)snprintf(label, sizeof label, "%.440s  (no file changes after)", text);
            }
            ov_add(a, label, seq, 0);
        }
        free(seq);
        free(text);
        if (!nl) {
            break;
        }
    }
    free(out);
    if (!a->ov_n) {
        ov_free(a);
        notice(a, DIM, "No messages to rewind to");
        return;
    }
    ov_refilter(a);
}

static void rewind_choose(app *a) {
    char seq[32], id[64];
    (void)snprintf(seq, sizeof seq, "%s", a->ov_id[a->ov_order[a->ov_sel]]);
    a->rw_undone = (int)a->ov_order[a->ov_sel] + 1; /* the list is newest first */
    ov_open(a, OV_REWIND_MODE, "Restore to before this message?  (up/down \xc2\xb7 enter \xc2\xb7 esc)",
            "The conversation forks before the message (the old one stays in /resume); files go back to how they were.");
    (void)snprintf(id, sizeof id, "both %s", seq);
    ov_add(a, "Restore conversation and files", id, 0);
    (void)snprintf(id, sizeof id, "conversation %s", seq);
    ov_add(a, "Restore conversation only", id, 0);
    (void)snprintf(id, sizeof id, "files %s", seq);
    ov_add(a, "Restore files only", id, 0);
    ov_add(a, "Never mind", "cancel", 0);
    ov_refilter(a);
}

/* Runs the rewind ID names ("MODE SEQ"); FORCE restores what was not refused. */
static void rewind_go(app *a, const char *id, int force) {
    char mode[16] = "", seq[32] = "", *out = NULL, *conv, *text;
    const char *args[10];
    int n = 0, rc;
    if (sscanf(id, "%15s %31s", mode, seq) != 2) {
        ov_free(a);
        return;
    }
    ov_free(a);
    args[n++] = "rewind";
    args[n++] = a->conversation;
    args[n++] = "--to";
    args[n++] = seq;
    if (strcmp(mode, "both") != 0) {
        args[n++] = strcmp(mode, "files") == 0 ? "--files" : "--conversation";
    }
    if (force) {
        args[n++] = "--force-partial";
    }
    args[n++] = "--json";
    args[n] = NULL;
    rc = run_sync(a, args, &out);
    if (rc == 3 && out) { /* refused: nothing done yet */
        char hint[1024] = "", key[48], *path, *why, again[64];
        size_t used = 0;
        for (int i = 0; i < 8; i++) {
            (void)snprintf(key, sizeof key, "$.refused[%d].path", i);
            if (!(path = jget(a, out, key))) {
                break;
            }
            (void)snprintf(key, sizeof key, "$.refused[%d].why", i);
            why = jget(a, out, key);
            used += (size_t)snprintf(hint + used, sizeof hint - used, "%s%s: %s", used ? "; " : "", path, why ? why : "");
            used = used < sizeof hint ? used : sizeof hint - 1;
            free(path);
            free(why);
        }
        {
            int more = 0;
            (void)snprintf(key, sizeof key, "$.refused[%d]", 8 + more);
            while (jget_has(a, out, key)) {
                more++;
                (void)snprintf(key, sizeof key, "$.refused[%d]", 8 + more);
            }
            if (more && used < sizeof hint) {
                (void)snprintf(hint + used, sizeof hint - used, "; and %d more", more);
            }
        }
        ov_open(a, OV_REWIND_CONFIRM, "Some files cannot be restored. Restore the rest?  (up/down \xc2\xb7 enter \xc2\xb7 esc)", hint);
        (void)snprintf(again, sizeof again, "%s %s", mode, seq);
        ov_add(a, "Restore the rest", again, 0);
        ov_add(a, "Cancel", "cancel", 0);
        ov_refilter(a);
        free(out);
        return;
    }
    if (rc != 0 || !out) {
        free(out);
        return;
    }
    {
        static const char *const kinds[] = {"restored", "deleted", "refused", "left", "failed"};
        char key[48], *v, line[256];
        for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
            for (int i = 0; i < 64; i++) {
                (void)snprintf(key, sizeof key, k == 2 ? "$.%s[%d].path" : "$.%s[%d]", kinds[k], i);
                if (!(v = jget(a, out, key))) {
                    break;
                }
                (void)snprintf(line, sizeof line, "%s %s", k < 2 ? kinds[k] : "not restored", v);
                notice(a, k < 2 ? DIM : YELLOW, "%s", line);
                free(v);
            }
        }
    }
    conv = jget(a, out, "$.conversation");
    text = jget(a, out, "$.text");
    if (conv) { /* the conversation went back: to a fork of it, or to a new one */
        if (!a->working) {
            hook_end(a, "other");
        }
        if (*conv) {
            notice(a, DIM, "\xe2\x94\x80 rewound: the %d message%s above %s undone; now in %s \xe2\x94\x80", a->rw_undone,
                   a->rw_undone == 1 ? "" : "s", a->rw_undone == 1 ? "is" : "are", conv);
            resume(a, conv);
        } else {
            a->conversation[0] = a->name[0] = a->pending_name[0] = a->conv_title[0] = a->unfinished[0] = '\0';
            a->ag.hud_n = a->ag.running = a->ag.perm = 0;
            notice(a, DIM, "\xe2\x94\x80 rewound: a new conversation \xe2\x94\x80");
        }
        tui_editor_set(a->ed, text ? text : "");
    } else {
        notice(a, DIM, "\xe2\x94\x80 rewound the files \xe2\x94\x80");
    }
    free(conv);
    free(text);
    free(out);
}

/* Enter on a request: Pi asks whether to summarize the branch left behind
 * (unless branchSummary.skipPrompt), then continues from there. */
static void tree_enter(app *a) {
    char *id = strdup(a->ov_id[a->ov_order[a->ov_sel]]), *space;
    ov_free(a);
    if (!id) {
        return;
    }
    space = strchr(id, ' ');
    *space = '\0';
    (void)snprintf(a->branch_at, sizeof a->branch_at, "%s", id);
    a->branch_sess[0] = '\0';
    if (space[1]) {
        (void)snprintf(a->branch_sess, sizeof a->branch_sess, "%.*s", (int)strcspn(space + 1, ","), space + 1);
    }
    free(id);
    if (strcmp(a->branch_sess, a->conversation) == 0) {
        notice(a, DIM, "already on %s", a->branch_sess);
        return;
    }
    if (cl_branch_skip_prompt()) {
        tree_go(a, 0, NULL);
    } else {
        summary_open(a);
    }
}

static void trust_open(app *a) {
    char real[PATH_MAX], hint[PATH_MAX + 64];
    int saved = cl_trust_get(trust_path(a, real));
    (void)snprintf(hint, sizeof hint, "%s \xe2\x80\x94 saved decision: %s", real, saved < 0 ? "none" : saved ? "trusted" : "untrusted");
    ov_open(a, OV_TRUST, "Workspace trust  (up/down \xc2\xb7 enter: save \xc2\xb7 esc)", hint);
    ov_add(a, "Trust this workspace", "yes", saved == 1);
    ov_add(a, "Do not trust this workspace", "no", saved == 0);
    ov_refilter(a);
    a->ov_sel = saved == 0;
}

static void prepare_hook_execs(const app *a) {
    const pic_tui_options *o = a->o;
    const char *argv[12];
    int hn = 0, reason_at;
    char owner[96];
    char **old_stop = stop_exec.envp, **old_quit = quit_exec.envp;
    stop_exec.envp = NULL;
    quit_exec.envp = NULL;
    free(old_stop);
    free(old_quit);
    if (!cl_hooks_configured()) {
        return;
    }
    argv[hn++] = o->self;
    argv[hn++] = "--db";
    argv[hn++] = o->db;
    argv[hn++] = "--workspace";
    argv[hn++] = o->workspace;
    if (a->trust_override == 1) {
        argv[hn++] = "--approve";
    } else if (a->trust_override == 0) {
        argv[hn++] = "--no-approve";
    }
    argv[hn++] = "hooks";
    argv[hn++] = "end";
    reason_at = hn;
    argv[hn++] = "other";
    argv[hn] = NULL;
    (void)snprintf(owner, sizeof owner, "PIC_HOOK_OWNER=%s", hook_owner);
    (void)pic_host_exec_prepare(&stop_exec, argv, owner);
    argv[reason_at] = "prompt_input_exit";
    (void)pic_host_exec_prepare(&quit_exec, argv, owner);
}

static void trust_save(app *a, int trusted) {
    char real[PATH_MAX];
    if (cl_trust_set(trust_path(a, real), trusted) == 0) {
        if (a->trust_override >= 0) {
            a->trust_override = -1;
            prepare_hook_execs(a);
        }
        notice(a, DIM, "saved trust decision: %s (%s)", trusted ? "trusted" : "untrusted", real);
    } else {
        notice(a, RED, "could not save the trust decision");
    }
}

/* Pipes INPUT to the command ARGV (found on PATH); its stdout in *out. 0 when
 * it ran and exited 0. */
static int run_piped(const char *const *argv, const char *input, char **out, int err_too, int limit) {
    int in[2], o[2];
    pid_t pid;
    app_text got = {NULL, 0, 0};
    size_t sent = 0, total = strlen(input);
    int status = 0, timed_out = 0;
    time_t stop = limit > 0 ? time(NULL) + limit : 0;
    *out = NULL;
    if (pipe(in) != 0) {
        return -1;
    }
    if (pipe(o) != 0) {
        close(in[0]);
        close(in[1]);
        return -1;
    }
    pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        (void)dup2(in[0], STDIN_FILENO);
        (void)dup2(o[1], STDOUT_FILENO);
        if (err_too) {
            (void)dup2(o[1], STDERR_FILENO);
        } else if (null >= 0) {
            (void)dup2(null, STDERR_FILENO);
        }
        close(in[0]);
        close(in[1]);
        close(o[0]);
        close(o[1]);
        (void)signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], (char *const *)(void *)(uintptr_t)argv);
        _exit(127);
    }
    close(in[0]);
    close(o[1]);
    if (pid < 0) {
        close(in[1]);
        close(o[0]);
        return -1;
    }
    (void)fcntl(in[1], F_SETFL, fcntl(in[1], F_GETFL) | O_NONBLOCK);
    int in_open = 1, out_open = 1;
    for (; in_open || out_open;) {
        struct pollfd p[2] = {{in_open ? in[1] : -1, POLLOUT, 0}, {out_open ? o[0] : -1, POLLIN, 0}};
        (void)poll(p, 2, 200);
        if (stop && time(NULL) >= stop) { /* too long: end the child, and what it said is the cause */
            (void)kill(pid, SIGTERM);
            timed_out = 1;
            break;
        }
        if (in_open && (p[0].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t w = sent < total ? write(in[1], input + sent, total - sent) : 0;
            if (w > 0) {
                sent += (size_t)w;
            }
            if (sent >= total || (w < 0 && errno != EAGAIN && errno != EINTR)) {
                close(in[1]);
                in_open = 0;
            }
        }
        if (out_open && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            char b[4096];
            ssize_t r = read(o[0], b, sizeof b);
            if (r > 0) {
                (void)text_add(&got, b, (size_t)r);
            } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
                close(o[0]);
                out_open = 0;
            }
        }
    }
    if (in_open) {
        close(in[1]);
    }
    if (out_open) {
        close(o[0]);
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    *out = got.buf ? got.buf : strdup("");
    if (timed_out) {
        free(*out);
        *out = strdup("pic: share: the publisher took more than 30 seconds; nothing is known to have been shared");
        return -1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/* /remote-control (/rc): remote control in one step, as Claude Code's /remote-control: with a
 * phone paired it turns pic remote on and shows two lines, whether it is on and the phone page's
 * address for this conversation, already copied; with none it goes straight to pairing one. The
 * QR code, the phones and pairing are behind keys (and /rc qr, devices, pair); /rc ssh is the ssh
 * page instead. The page is the overlay's data. Pairing, unpairing and reset run pic remote in a
 * child, with the store's key handed down: the store is unlocked here first, as for a request. */
enum { RC_OFFER, RC_CODE, RC_ANSWERED };
enum { RC_MAIN, RC_DEVICES, RC_QR };
enum { COPY_NONE, COPY_NATIVE, COPY_TERMINAL }; /* copy_text: nowhere, the system's clipboard, or asked of the terminal (OSC 52) */
#define RC_LINK '\x03' /* a page line that is a link: never cut, wrapped by the terminal itself */
#define RC_DIM '\x04'  /* a quiet page line */
static void login_end(app *a);
static void rc_status_load(app *a);
static void rc_toggle(app *a, int on);

/* Appends to a malloc'd page; on failure it stays as it was. */
static void rc_page_add(char **s, size_t *len, const char *add) {
    size_t n = strlen(add);
    char *grown = realloc(*s, *len + n + 1);
    if (grown) {
        memcpy(grown + *len, add, n + 1);
        *s = grown;
        *len += n;
    }
}

/* The paired phones, from pic remote devices --json: rc_ndev is -1 while the store is locked. */
static void rc_devices_load(app *a) {
    const char *args[] = {"remote", "devices", "--json", NULL};
    char *out = NULL;
    a->rc_ndev = 0;
    a->rc_running = 0;
    if (pic_cred_state() == PIC_CRED_LOCKED && pic_cred_quiet(NULL, 0) != 0) {
        a->rc_ndev = -1;
        return;
    }
    if (pic_cred_state() != PIC_CRED_OPEN || run_sync(a, args, &out) != 0 || !out) {
        free(out);
        return;
    }
    a->rc_running = (int)jnum(a, out, "$.running");
    for (int i = 0; i < 8; i++) {
        char path[48], *id, *name;
        long long seen;
        (void)snprintf(path, sizeof path, "$.devices[%d].id", i);
        if (!(id = jget(a, out, path))) {
            break;
        }
        (void)snprintf(path, sizeof path, "$.devices[%d].name", i);
        name = jget(a, out, path);
        (void)snprintf(path, sizeof path, "$.devices[%d].seenMs", i);
        seen = jnum(a, out, path);
        (void)snprintf(a->rc_dev[i], sizeof a->rc_dev[i], "%s", id);
        (void)snprintf(a->rc_devname[i], sizeof a->rc_devname[i], "%s", name ? name : "");
        if (seen > 0) {
            time_t t = (time_t)(seen / 1000);
            struct tm tm;
            (void)localtime_r(&t, &tm);
            (void)strftime(a->rc_devseen[i], sizeof a->rc_devseen[i], "last seen %Y-%m-%d %H:%M", &tm);
        } else {
            (void)snprintf(a->rc_devseen[i], sizeof a->rc_devseen[i], "never seen");
        }
        a->rc_ndev = i + 1;
        free(id);
        free(name);
    }
    free(out);
}

/* Appends TEXT's QR code to the page, each line marked for overlay_lines to colour. */
static void rc_page_qr(char **page, size_t *len, const char *text) {
    int rows = 0;
    char *qr = tui_remote_qr(text, 1, &rows);
    for (char *at = qr, *nl; at && (nl = strchr(at, '\n')) != NULL; at = nl + 1) {
        char mark[2] = {TUI_REMOTE_QR, '\0'};
        *nl = '\0';
        rc_page_add(page, len, mark);
        rc_page_add(page, len, at);
        rc_page_add(page, len, "\n");
    }
    free(qr);
}

/* The phone page's address for this conversation, from pic rc --link (no passphrase). */
static void rc_link_load(app *a) {
    const char *args[] = {"rc", "--link", "--session", a->conversation, NULL};
    char *out = NULL;
    a->rc_link[0] = '\0';
    if (run_sync(a, args, &out) == 0 && out) {
        out[strcspn(out, "\r\n")] = '\0';
        (void)snprintf(a->rc_link, sizeof a->rc_link, "%s", out);
    }
    free(out);
}

/* How the link got to a clipboard, for the first line of /rc. */
static const char *rc_copy_said(int how, int ssh_command) {
    return how == COPY_NATIVE     ? (ssh_command ? "Copied the command to the clipboard" : "link copied to the clipboard")
           : how == COPY_TERMINAL ? (ssh_command ? "Sent the command to the terminal's clipboard" : "link sent to the terminal's clipboard")
                                  : (ssh_command ? "Could not copy: select the command" : "select the link to copy it");
}

/* The link, on rows of its own from the first column so the terminal's own selection takes it. */
static void rc_page_link(char **page, size_t *len, const char *link) {
    char mark[2] = {RC_LINK, '\0'};
    rc_page_add(page, len, mark);
    rc_page_add(page, len, link);
    rc_page_add(page, len, "\n");
}

static void rc_page_dim(char **page, size_t *len, const char *text) {
    char mark[2] = {RC_DIM, '\0'};
    rc_page_add(page, len, mark);
    rc_page_add(page, len, text);
    rc_page_add(page, len, "\n");
}

/* The overlay's title and page for where /rc is. With a phone paired that is two lines, whether
 * it is on and the link, and one quiet line of keys; the phones, the QR code, a pairing and the
 * ssh page are each a page of their own behind those keys. */
static void rc_render(app *a) {
    char *page = NULL, line[2200];
    size_t len = 0;
    a->ov_hint[0] = '\0';
    if (a->rc_ssh) {
        char *ssh = tui_remote_page(&a->rc_info);
        (void)snprintf(a->ov_title, sizeof a->ov_title, "Remote control over ssh  (c: copy the ssh command \xc2\xb7 esc: close)");
        if (ssh) {
            rc_page_add(&page, &len, ssh);
            free(ssh);
        }
        if (a->rc_copied >= 0) {
            (void)snprintf(a->ov_hint, sizeof a->ov_hint, "%s", rc_copy_said(a->rc_copied, 1));
        }
    } else if (a->rc_pairing) {
        (void)snprintf(a->ov_title, sizeof a->ov_title, "Pair a phone");
        if (a->rc_stage == RC_OFFER && a->rc_url[0] && !a->rc_cancel_ms) {
            int qrows = 0;
            const char *src = a->rc_qr_url[0] ? a->rc_qr_url : a->rc_url;
            page = tui_remote_qr(src, 1, &qrows);
            if (!page) {
                page = strdup("");
            }
            if (a->rc_copy_msg[0]) {
                (void)snprintf(a->ov_hint, sizeof a->ov_hint, "%s", a->rc_copy_msg);
            }
        } else {
            page = strdup("");
        }
    } else if (a->rc_devices == 0 && a->rc_view != RC_DEVICES) {
        (void)snprintf(a->ov_title, sizeof a->ov_title, "\xe2\x97\x8b No phone is paired");
        rc_page_dim(&page, &len, "p pair a phone \xc2\xb7 /rc ssh \xc2\xb7 esc close");
    } else if (a->rc_view == RC_QR) {
        (void)snprintf(a->ov_title, sizeof a->ov_title, "%s  (esc: %s)", a->conversation[0] ? "This conversation, for a phone's camera" : "pic, for a phone's camera",
                       a->rc_direct ? "close" : "back");
        rc_page_qr(&page, &len, a->rc_link);
        rc_page_link(&page, &len, a->rc_link);
    } else if (a->rc_view == RC_DEVICES) {
        (void)snprintf(a->ov_title, sizeof a->ov_title, "Paired phones  (%s \xc2\xb7 p: pair \xc2\xb7 esc: %s)",
                       a->rc_ndev < 0 ? "u: unlock to list them" : a->rc_ndev == 0 ? "R then y: reset" : a->rc_ndev == 1 ? "1 then y: unpair \xc2\xb7 R then y: reset"
                                                                                    : "1-8 then y: unpair \xc2\xb7 R then y: reset",
                       a->rc_direct ? "close" : "back");
        if (a->rc_ndev < 0) {
            (void)snprintf(line, sizeof line, "%d phone%s paired; their names are sealed in pic's credential store.\n", a->rc_devices,
                           a->rc_devices == 1 ? "" : "s");
            rc_page_add(&page, &len, line);
        }
        for (int i = 0; i < a->rc_ndev; i++) {
            (void)snprintf(line, sizeof line, "  %d  %s, %s\n", i + 1, a->rc_devname[i], a->rc_devseen[i]);
            rc_page_add(&page, &len, line);
        }
        if (a->rc_ndev == 0) {
            rc_page_add(&page, &len, "  none\n");
        }
        if (a->rc_agent[0]) {
            (void)snprintf(line, sizeof line, "Remote control starts when you log in (%s).", a->rc_agent);
            rc_page_dim(&page, &len, line);
        } else {
            rc_page_dim(&page, &len, "Remote control does not start when you log in; pic remote install in a shell sets that up.");
        }
        if (a->rc_confirm >= 1 && a->rc_confirm <= a->rc_ndev) {
            (void)snprintf(a->ov_hint, sizeof a->ov_hint, "Unpair %s? [y/N]", a->rc_devname[a->rc_confirm - 1]);
        } else if (a->rc_confirm == 9) {
            (void)snprintf(a->ov_hint, sizeof a->ov_hint,
                           "Reset remote control: unpair every phone and delete its keys and mailbox? [y/N]");
        }
    } else {
        const char *mark = "\xe2\x97\x8c", *state = "Remote control is on, connecting\xe2\x80\xa6";
        if (!a->rc_on) {
            mark = "\xe2\x97\x8b";
            state = "Remote control is off";
        } else if (strcmp(a->rc_state, "connected") == 0) {
            mark = "\xe2\x97\x8f";
            state = "Remote control is on";
        } else if (strcmp(a->rc_state, "reconnecting") == 0) {
            state = "Remote control is on, reconnecting\xe2\x80\xa6";
        }
        if (a->rc_link[0] && a->rc_on) {
            (void)snprintf(a->ov_title, sizeof a->ov_title, "%s %s \xc2\xb7 %s", mark, state, rc_copy_said(a->rc_copied, 0));
        } else {
            (void)snprintf(a->ov_title, sizeof a->ov_title, "%s %s", mark, state);
        }
        if (a->rc_link[0]) {
            rc_page_link(&page, &len, a->rc_link);
        }
        if (a->rc_on && strcmp(a->rc_state, "reconnecting") == 0) {
            (void)snprintf(line, sizeof line, "Attempt %d, next try in %ld s%s%s\n", a->rc_attempts, (a->rc_retry_ms + 999) / 1000,
                           a->rc_err[0] ? ": " : "", a->rc_err);
            rc_page_add(&page, &len, line);
        }
        if (a->rc_on && a->rc_stale) {
            rc_page_add(&page, &len, "! It runs an older pic than the one installed now; r restarts it.\n");
        }
    }
    if (a->rc_note[0] && !a->rc_pairing) {
        (void)snprintf(line, sizeof line, "%s\n", a->rc_note);
        rc_page_add(&page, &len, line);
    }
    if (a->rc_confirm == 10 && !a->rc_ssh && !a->rc_pairing && a->rc_view == RC_MAIN) {
        (void)snprintf(a->ov_hint, sizeof a->ov_hint, "Turn remote control off? [y/N]");
    } else if (!a->rc_ssh && !a->rc_pairing && a->rc_devices > 0 && a->rc_view == RC_MAIN) {
        (void)snprintf(line, sizeof line,
                       "c copy \xc2\xb7 q QR code \xc2\xb7 p pair \xc2\xb7 d devices \xc2\xb7 s turn %s \xc2\xb7 /rc ssh \xc2\xb7 esc close",
                       a->rc_on ? "off" : "on");
        rc_page_dim(&page, &len, line);
    }
    free(a->ov_data);
    a->ov_data = page;
}

static int copy_text(const char *t);

/* The link goes to the clipboard as /rc shows it, so the panel can be closed at once. */
static void rc_copy(app *a) {
    const char *t = a->rc_ssh ? a->rc_info.command : a->rc_link;
    if (*t) {
        a->rc_copied = copy_text(t);
    }
}

static void rc_key(app *a, char c);

/* /rc [ssh | pair | devices | qr | off]. */
static void remote_open(app *a, const char *arg) {
    char real[PATH_MAX];
    static const char *const words[] = {"", "ssh", "pair", "devices", "qr", "off"};
    int word = -1;
    for (int i = 0; i < (int)(sizeof words / sizeof words[0]); i++) {
        if (strcmp(arg, words[i]) == 0) {
            word = i;
        }
    }
    if (word < 0) {
        notice(a, RED, "/rc takes nothing, or pair, devices, qr, off or ssh");
        return;
    }
    if (word == 5) { /* off: no panel */
        rc_status_load(a);
        if (a->rc_on) {
            rc_toggle(a, 0);
        }
        a->rc_note[0] = '\0';
        notice(a, DIM, "Remote control is off");
        return;
    }
    a->rc_ssh = word == 1;
    a->rc_view = word == 3 ? RC_DEVICES : word == 4 ? RC_QR : RC_MAIN;
    a->rc_direct = a->rc_view != RC_MAIN;
    a->rc_auto = 0;
    a->rc_confirm = 0;
    a->rc_copied = -1;
    a->rc_note[0] = '\0';
    a->rc_link[0] = '\0';
    if (a->rc_ssh) {
        tui_remote_info(&a->rc_info, a->o->self, realpath(a->o->workspace, real) ? real : a->o->workspace, a->conversation);
    }
    ov_open(a, OV_REMOTE, "Remote control", "");
    ov_add(a, "", "", 0);
    ov_refilter(a);
    if (!a->rc_ssh) {
        rc_status_load(a);
        rc_devices_load(a);
        if (a->rc_devices > 0) {
            rc_link_load(a);
            if (a->rc_view == RC_MAIN && word == 0) {
                rc_copy(a);
            }
        }
    }
    rc_render(a);
    if (!a->ov_data) {
        ov_free(a);
        notice(a, RED, "out of memory");
        return;
    }
    if (a->rc_ssh) {
        return;
    }
    if (a->rc_devices == 0 || word == 2) { /* nothing to turn on yet: pairing is the one step */
        a->rc_auto = a->rc_devices == 0;
        rc_key(a, 'p');
    } else if (!a->rc_on && word == 0) { /* /rc turns remote control on */
        rc_key(a, 'S');
    }
}

/* p: pic remote pair --pipe in a child, its lines read by rc_pump. */
static void rc_pair_start(app *a) {
    const char *args[] = {"remote", "pair", "--pipe", NULL};
    a->rc_note[0] = a->rc_url[0] = a->rc_qr_url[0] = a->rc_pair_code[0] = a->rc_copy_msg[0] = a->rc_name[0] = a->rc_code[0] = '\0';
    a->rc_confirm = 0;
    if (spawn_in(a, &a->rc_child, args, 1) != 0) {
        (void)snprintf(a->rc_note, sizeof a->rc_note, "\xe2\x9c\x97 could not start pic remote pair");
        rc_render(a);
        return;
    }
    a->rc_pairing = 1;
    a->rc_stage = RC_OFFER;
    a->rc_cancel_ms = 0;
    rc_render(a);
}

/* Unpair the phone numbered N (1-8), or reset (9), after its y. */
static void rc_confirmed(app *a, int n) {
    const char *args[4] = {"remote", "reset", NULL, NULL};
    char *out = NULL;
    if (n >= 1 && n <= a->rc_ndev) {
        args[1] = "unpair";
        args[2] = a->rc_dev[n - 1];
    }
    if (run_sync(a, args, &out) == 0) {
        if (n == 9) {
            (void)snprintf(a->rc_note, sizeof a->rc_note, "Reset: every phone unpaired, remote control's keys deleted.");
        } else {
            (void)snprintf(a->rc_note, sizeof a->rc_note, "Unpaired %s.", a->rc_devname[n - 1]);
        }
    } else {
        (void)snprintf(a->rc_note, sizeof a->rc_note, "\xe2\x9c\x97 %s did not finish", n == 9 ? "the reset" : "unpairing");
    }
    free(out);
    a->rc_confirm = 0;
    rc_devices_load(a);
    rc_status_load(a); /* how many are left, and whether it still runs */
}

/* A key on /rc's page, out of a pairing: p, R, a phone's number, or a y for one of them. A key
 * that needs the store while it is locked asks for the passphrase first and comes back here. */
static void rc_key(app *a, char c) {
    if (a->rc_confirm) {
        int n = a->rc_confirm;
        a->rc_confirm = 0;
        if ((c == 'y' || c == 'Y') && n == 10) {
            rc_toggle(a, 0);
        } else if (c == 'y' || c == 'Y') {
            rc_confirmed(a, n);
        }
        rc_render(a);
        return;
    }
    if (c != 'p' && c != 'R' && c != 's' && c != 'S' && c != 'u' && c != 'r' && !(c >= '1' && c <= '8')) {
        return;
    }
    if (c == 'r' && !(a->rc_on && a->rc_stale)) {
        return;
    }
    if (c == 's' && a->rc_on) { /* off needs no key, but a stray s must not do it unasked */
        a->rc_confirm = 10;
        rc_render(a);
        return;
    }
    if (pic_cred_state() != PIC_CRED_OPEN) { /* pic remote's keys are sealed under the store's */
        char err[256] = "";
        int q = pic_cred_quiet(err, sizeof err);
        if (q < 0) {
            (void)snprintf(a->rc_note, sizeof a->rc_note, "%s", err);
            rc_render(a);
            return;
        }
        if (q == 0) {
            rc_key(a, c);
            return;
        }
        login_end(a);
        (void)snprintf(a->lg_provider, sizeof a->lg_provider, "remote control");
        a->lg_request = 1;
        a->lg_after = AFTER_RC;
        a->rc_after = c;
        a->lg = pic_cred_state() == PIC_CRED_NEW ? LG_PASS_NEW : LG_PASS;
        return;
    }
    a->rc_note[0] = '\0';
    if (c == 'p') {
        rc_pair_start(a);
        return;
    }
    if (c == 'u') {
        rc_devices_load(a);
        rc_render(a);
        return;
    }
    if (c == 's' || c == 'S') {
        if (!a->rc_on) {
            rc_toggle(a, 1);
        }
        rc_render(a);
        return;
    }
    if (c == 'r') { /* a pic remote too old to restart itself is stopped and started here */
        const char *args[] = {"remote", "restart", NULL};
        char *out = NULL;
        int ok = run_sync(a, args, &out) == 0;
        free(out);
        if (!ok) {
            rc_toggle(a, 0);
            rc_toggle(a, 1);
        }
        rc_status_load(a);
        (void)snprintf(a->rc_note, sizeof a->rc_note, a->rc_on && !a->rc_stale ? "pic remote restarted." : "\xe2\x9c\x97 pic remote did not restart");
        rc_render(a);
        return;
    }
    a->rc_confirm = c == 'R' ? 9 : c - '0' <= a->rc_ndev ? c - '0' : 0;
    rc_render(a);
}

/* The store opened for a key on /rc's page: the phones are listed, then the key goes on. */
static void rc_after_unlock(app *a) {
    char c = a->rc_after;
    a->rc_after = '\0';
    if (a->ov != OV_REMOTE) {
        return;
    }
    rc_devices_load(a);
    rc_render(a);
    if (c) {
        rc_key(a, c);
    }
}

/* Esc: a pairing is asked to stop (the phone hears no); a stubborn one is killed after 3 s. */
static void rc_cancel(app *a) {
    if (!a->rc_cancel_ms) {
        (void)kill(a->rc_child.pid, SIGTERM);
        a->rc_cancel_ms = now_ms();
        rc_render(a);
    }
}

/* The pairing's lines and, once it has ended, the list again with what happened. */
static void rc_pump(app *a) {
    app_child *c = &a->rc_child;
    int done = drain(c), status = 0;
    char *nl;
    while (c->outbuf.buf && (nl = memchr(c->outbuf.buf, '\n', c->outbuf.len))) {
        size_t used = (size_t)(nl - c->outbuf.buf) + 1;
        *nl = '\0';
        if (c->outbuf.buf[0] == '{') {
            char *type = jget(a, c->outbuf.buf, "$.type");
            if (type && strcmp(type, "offer") == 0) {
                char *url = jget(a, c->outbuf.buf, "$.url");
                char *code = jget(a, c->outbuf.buf, "$.code");
                char *qurl = jget(a, c->outbuf.buf, "$.qrUrl");
                (void)snprintf(a->rc_url, sizeof a->rc_url, "%s", url ? url : "");
                (void)snprintf(a->rc_pair_code, sizeof a->rc_pair_code, "%s", code ? code : "");
                (void)snprintf(a->rc_qr_url, sizeof a->rc_qr_url, "%s", qurl && *qurl ? qurl : a->rc_url);
                free(url);
                free(code);
                free(qurl);
            } else if (type && strcmp(type, "code") == 0) {
                char *name = jget(a, c->outbuf.buf, "$.name"), *code = jget(a, c->outbuf.buf, "$.code");
                (void)snprintf(a->rc_name, sizeof a->rc_name, "%s", name ? name : "");
                (void)snprintf(a->rc_code, sizeof a->rc_code, "%s", code ? code : "");
                a->rc_copy_msg[0] = '\0';
                a->rc_stage = RC_CODE;
                free(name);
                free(code);
            } else if (type && strcmp(type, "paired") == 0) {
                (void)snprintf(a->rc_note, sizeof a->rc_note, "Paired %s.", a->rc_name);
            } else if (type && strcmp(type, "refused") == 0) {
                (void)snprintf(a->rc_note, sizeof a->rc_note, "Not paired.");
            } else if (type && strcmp(type, "expired") == 0) {
                (void)snprintf(a->rc_note, sizeof a->rc_note, "The pairing offer expired.");
            } else if (type && strcmp(type, "cancelled") == 0) {
                (void)snprintf(a->rc_note, sizeof a->rc_note, "Pairing cancelled.");
            } else if (type && strcmp(type, "error") == 0) {
                char *m = jget(a, c->outbuf.buf, "$.message");
                (void)snprintf(a->rc_note, sizeof a->rc_note, "\xe2\x9c\x97 %s", m ? m : "pairing failed");
                free(m);
            }
            free(type);
        }
        memmove(c->outbuf.buf, c->outbuf.buf + used, c->outbuf.len - used + 1);
        c->outbuf.len -= used;
    }
    if (a->rc_cancel_ms > 0 && now_ms() - a->rc_cancel_ms > 3000) {
        (void)kill(c->pid, SIGKILL);
        a->rc_cancel_ms = -1;
    }
    if (done) {
        while (waitpid(c->pid, &status, 0) < 0 && errno == EINTR) {
        }
        if (c->in >= 0) {
            close(c->in);
        }
        if (!a->rc_note[0]) {
            (void)snprintf(a->rc_note, sizeof a->rc_note, a->rc_cancel_ms ? "Pairing cancelled." : "Not paired.");
        }
        free(c->outbuf.buf);
        free(c->errbuf.buf);
        memset(c, 0, sizeof *c);
        c->in = c->out = c->err = -1;
        a->rc_pairing = 0;
        if (a->ov == OV_REMOTE) {
            int paired = strncmp(a->rc_note, "Paired ", 7) == 0, auto_cancelled = a->rc_auto && a->rc_cancel_ms;
            char said[sizeof a->rc_note];
            a->rc_cancel_ms = 0;
            a->rc_auto = 0;
            rc_devices_load(a);
            rc_status_load(a);
            if (auto_cancelled && a->rc_devices == 0) { /* Esc on /rc's own pairing: back to the conversation */
                ov_free(a);
                return;
            }
            if (paired && !a->rc_on) { /* the first phone: remote control goes on */
                (void)snprintf(said, sizeof said, "%s", a->rc_note);
                rc_toggle(a, 1);
                (void)snprintf(a->rc_note, sizeof a->rc_note, "%s", said);
            }
            if (a->rc_devices > 0) {
                int had = a->rc_link[0] != '\0';
                rc_link_load(a);
                if (!had && a->rc_view == RC_MAIN) { /* the first phone: its link, as /rc gives it */
                    rc_copy(a);
                }
            }
        }
        a->rc_cancel_ms = 0;
    }
    if (a->ov == OV_REMOTE) {
        rc_render(a);
    }
}

/* ---- /rc: pic remote, started from here detached ---------------------------------------------
 * /rc turns remote control on: pic remote in a session of its own (it outlives this interface),
 * with the store's key on an inherited pipe (cred.h, pic_cred_handoff), never in argv or the
 * environment's values; its output goes to ~/.pic/remote.log. One that dies of a signal while
 * this runs is started again, after 1 s, doubling to 30. */

static void rc_status_load(app *a) {
    const char *args[] = {"remote", "status", "--json", NULL};
    char *out = NULL, *v;
    a->rc_status_at = now_ms();
    if (run_sync(a, args, &out) != 0 || !out) {
        free(out);
        return;
    }
    a->rc_on = (int)jnum(a, out, "$.running");
    a->rc_devices = (int)jnum(a, out, "$.devices");
    a->rc_attempts = (int)jnum(a, out, "$.attempts");
    a->rc_retry_ms = (long)jnum(a, out, "$.retryInMs");
    a->rc_stale = (int)jnum(a, out, "$.stale");
    v = jget(a, out, "$.state");
    (void)snprintf(a->rc_state, sizeof a->rc_state, "%s", v ? v : "");
    free(v);
    v = jget(a, out, "$.relay");
    (void)snprintf(a->rc_relay, sizeof a->rc_relay, "%s", v ? v : "");
    free(v);
    v = jget(a, out, "$.error");
    (void)snprintf(a->rc_err, sizeof a->rc_err, "%s", v ? v : "");
    free(v);
    v = jget(a, out, "$.loginAgent");
    (void)snprintf(a->rc_agent, sizeof a->rc_agent, "%s", v ? v : "");
    free(v);
    a->rc_watch = 0;
    for (int i = 0; i < 16 && a->conversation[0]; i++) { /* phones following this conversation, on screen */
        char path[48], *name, *sess;
        size_t sn, cn = strlen(a->conversation);
        (void)snprintf(path, sizeof path, "$.phones[%d].name", i);
        if (!(name = jget(a, out, path))) {
            break;
        }
        (void)snprintf(path, sizeof path, "$.phones[%d].session", i);
        sess = jget(a, out, path);
        (void)snprintf(path, sizeof path, "$.phones[%d].visible", i);
        sn = sess ? strlen(sess) : 0;
        if (sn > cn && sess[sn - cn - 1] == '/' && strcmp(sess + sn - cn, a->conversation) == 0 && jnum(a, out, path) == 1) {
            if (!a->rc_watch++) {
                (void)snprintf(a->rc_watch_name, sizeof a->rc_watch_name, "%s", name);
            }
        }
        free(name);
        free(sess);
    }
    free(out);
}

static int rcp_start(app *a) {
    char log[PATH_MAX], num[16];
    const char *home = getenv("HOME");
    int keyfd, fd;
    pid_t pid;
    if (pic_cred_state() != PIC_CRED_OPEN || !home) {
        return -1;
    }
    (void)snprintf(log, sizeof log, "%s/.pic/remote.log", home);
    fd = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    keyfd = pic_cred_handoff();
    pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_RDONLY);
        sigset_t none;
        sigemptyset(&none);
        (void)sigprocmask(SIG_SETMASK, &none, NULL);
        (void)setsid();
        if (keyfd >= 0) {
            (void)fcntl(keyfd, F_SETFD, 0);
            (void)snprintf(num, sizeof num, "%d", keyfd);
            (void)setenv("PIC_KEY_FD", num, 1);
        }
        if (null >= 0) {
            (void)dup2(null, STDIN_FILENO);
        }
        if (fd >= 0) {
            (void)dup2(fd, STDOUT_FILENO);
            (void)dup2(fd, STDERR_FILENO);
        }
        for (int sig = 1; sig < 32; sig++) {
            if (sig != SIGKILL && sig != SIGSTOP) {
                (void)signal(sig, SIG_DFL);
            }
        }
        execl(a->o->self, a->o->self, "remote", "--detached", (char *)NULL);
        _exit(127);
    }
    if (keyfd >= 0) {
        close(keyfd);
    }
    if (fd >= 0) {
        close(fd);
    }
    if (pid < 0) {
        return -1;
    }
    a->rcp_pid = pid;
    a->rcp_want = 1;
    a->rcp_restart_at = now_ms(); /* when it started, for the crash count */
    return 0;
}

/* Each turn of the loop: the one started here, if it ended, and starting it again. */
static void rcp_tick(app *a) {
    long now = now_ms();
    if (a->rcp_pid > 0) {
        int st = 0;
        if (waitpid(a->rcp_pid, &st, WNOHANG) == a->rcp_pid) {
            a->rcp_pid = 0;
            if (WIFSIGNALED(st) && WTERMSIG(st) != SIGTERM && WTERMSIG(st) != SIGINT && WTERMSIG(st) != SIGHUP) {
                long wait;
                if (now - a->rcp_restart_at > 60000) {
                    a->rcp_crashes = 0; /* it had run a while: this is not a crash loop */
                }
                wait = 1000L << (a->rcp_crashes < 5 ? a->rcp_crashes : 5);
                a->rcp_crashes++;
                a->rcp_restart_at = now + (wait > 30000 ? 30000 : wait);
                notice(a, YELLOW, "pic remote ended (signal %d); starting it again", WTERMSIG(st));
            } else {
                a->rcp_want = 0;
                if (WIFEXITED(st) && WEXITSTATUS(st) != 0) {
                    notice(a, YELLOW, "pic remote stopped (exit %d): ~/.pic/remote.log says why", WEXITSTATUS(st));
                }
            }
            a->rc_status_at = 0; /* /rc looks again */
        }
    }
    if (a->rcp_want && a->rcp_pid == 0 && now >= a->rcp_restart_at) {
        rc_status_load(a);
        if (a->rc_on) {
            a->rcp_want = 0; /* someone else's runs: nothing to keep here */
        } else if (rcp_start(a) != 0) {
            a->rcp_restart_at = now + 30000;
        }
    }
    if (a->ov == OV_REMOTE && !a->rc_ssh && !a->rc_pairing && !a->lg && now - a->rc_status_at > 2000) {
        rc_status_load(a);
        rc_render(a);
    } else if (a->ov != OV_REMOTE && now - a->rc_status_at > 10000) { /* the footer's "remote on" */
        a->rc_status_at = now;
        if (a->rc_on || a->rcp_want || cl_remote_phones() > 0) {
            rc_status_load(a);
        } else {
            a->rc_on = 0;
        }
    }
}

/* s on /rc: turn remote control on (start pic remote here) or off (pic remote stop). */
static void rc_toggle(app *a, int on) {
    if (!on) {
        const char *args[] = {"remote", "stop", NULL};
        char *out = NULL;
        a->rcp_want = 0;
        (void)run_sync(a, args, &out);
        free(out);
    } else if (a->rc_devices == 0) {
        (void)snprintf(a->rc_note, sizeof a->rc_note, "Pair a phone first (p).");
    } else if (rcp_start(a) != 0) {
        (void)snprintf(a->rc_note, sizeof a->rc_note, "\xe2\x9c\x97 could not start pic remote");
    } else {
        int i = 0;
        a->rcp_crashes = 0;
        do { /* its first word, so the page says something true */
            struct timespec ts = {0, 50000000L};
            (void)nanosleep(&ts, NULL);
            rc_status_load(a);
        } while (!a->rc_on && ++i < 40);
    }
    rc_status_load(a);
}

/* "remote:DEVICE" as the phone's name; the names are sealed, so this needs the store open. */
static const char *rc_origin_name(app *a, const char *origin) {
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < a->rc_norigin; i++) {
            if (strcmp(a->rc_origin[i], origin) == 0) {
                return a->rc_oname[i];
            }
        }
        if (pass || pic_cred_state() != PIC_CRED_OPEN || now_ms() - a->rc_names_at < 30000) {
            break;
        }
        {
            const char *args[] = {"remote", "devices", "--json", NULL};
            char *out = NULL;
            a->rc_names_at = now_ms();
            a->rc_norigin = 0;
            if (run_sync(a, args, &out) == 0 && out) {
                for (int i = 0; i < 8; i++) {
                    char path[48], *o, *n;
                    (void)snprintf(path, sizeof path, "$.devices[%d].origin", i);
                    if (!(o = jget(a, out, path))) {
                        break;
                    }
                    (void)snprintf(path, sizeof path, "$.devices[%d].name", i);
                    n = jget(a, out, path);
                    (void)snprintf(a->rc_origin[i], sizeof a->rc_origin[i], "%s", o);
                    (void)snprintf(a->rc_oname[i], sizeof a->rc_oname[i], "%s", n ? n : "your phone");
                    a->rc_norigin = i + 1;
                    free(o);
                    free(n);
                }
            }
            free(out);
        }
    }
    return "your phone";
}

/* ---- following this conversation while idle --------------------------------------------------
 * pic attach --from end in a child while no request of this interface runs: a request started
 * elsewhere (a phone's prompt, another terminal's) shows here as it is committed, and a message
 * typed meanwhile goes to it through the inbox (pic send). It stops before a request starts
 * here (a reply or a ! command), and starts again after, from the end, so nothing is shown twice. */

static void fw_stop(app *a) {
    if (!a->fw_on) {
        return;
    }
    (void)kill(a->fw.pid, SIGKILL); /* it only reads; and a child may inherit a mask that holds SIGTERM */
    while (waitpid(a->fw.pid, NULL, 0) < 0 && errno == EINTR) {
    }
    if (a->fw.in >= 0) {
        close(a->fw.in);
    }
    if (a->fw.out >= 0) {
        close(a->fw.out);
    }
    if (a->fw.err >= 0) {
        close(a->fw.err);
    }
    free(a->fw.outbuf.buf);
    free(a->fw.errbuf.buf);
    memset(&a->fw, 0, sizeof a->fw);
    a->fw.in = a->fw.out = a->fw.err = -1;
    a->fw_on = 0;
    if (a->ext_running) {
        a->ext_running = 0;
        commit_stream(a);
    }
    for (int i = 0; i < 8; i++) {
        free(a->ext_sent[i]);
        a->ext_sent[i] = NULL;
    }
}

static void fw_event(app *a, const char *ev) {
    char *type = jget(a, ev, "$.type");
    if (!type) {
        return;
    }
    if (strcmp(type, "agent_start") == 0) { /* not this interface's: its model and window stay */
        char *req = jget(a, ev, "$.request");
        if (req && strcmp(req, a->unfinished) == 0) { /* another pic took the interrupted request up */
            a->unfinished[0] = '\0';
        }
        a->ext_running = 1;
        a->finishing = 0;
        if (req && strncmp(req, "inbox:wake:", 11) == 0) { /* a loop's run: Esc stops it and pauses the loop */
            long id = strtol(req + 11, NULL, 10);
            const char *kind = "loop";
            char name[24];
            (void)snprintf(name, sizeof name, "L%ld", id);
            for (int i = 0; i < a->wk_n; i++) {
                if (strtol(a->wk[i].name + 1, NULL, 10) == id) {
                    kind = a->wk[i].kind;
                    (void)snprintf(name, sizeof name, "%s", a->wk[i].name);
                }
            }
            notice(a, DIM, "%s %s is running here: type to steer it, Esc stops it and pauses the %s.", wk_Word(kind), name, wk_word(kind));
        } else {
            notice(a, DIM, "A request from elsewhere is running here: type to steer it, Esc stops it.");
        }
        free(req);
    } else if (strcmp(type, "agent_end") == 0 && jget_is(a, ev, "$.status", "interrupted")) {
        /* the pic running it is gone: what it streamed is not in the conversation; it can be resumed */
        char *req = jget(a, ev, "$.request"), *model = jget(a, ev, "$.model");
        a->ext_running = 0;
        blocks_flush(a, 1);
        if (a->stream.len || a->stream_off > 0) {
            notice(a, YELLOW, "(the reply above was cut off)");
        }
        text_clear(&a->stream);
        text_clear(&a->thinking);
        a->stream_off = 0;
        a->stream_fence = 0;
        if (req && !a->working) {
            (void)snprintf(a->unfinished, sizeof a->unfinished, "%s", req);
            (void)snprintf(a->unfinished_model, sizeof a->unfinished_model, "%s", model ? model : "");
            notice(a, YELLOW, "the pic running that request stopped: Enter to resume it here, Esc to drop it");
        }
        for (int i = 0; i < 8; i++) {
            free(a->ext_sent[i]);
            a->ext_sent[i] = NULL;
        }
        ag_fetch_counts(a);
        if (a->ag.on && !a->ag.steer_id[0]) {
            ag_build(a);
        }
        free(req);
        free(model);
    } else {
        on_event(a, ev);
        if (strcmp(type, "agent_end") == 0) {
            a->ext_running = 0;
            for (int i = 0; i < 8; i++) {
                free(a->ext_sent[i]);
                a->ext_sent[i] = NULL;
            }
            ag_fetch_counts(a);
            if (a->ag.on && !a->ag.steer_id[0]) {
                ag_build(a);
            }
        }
    }
    free(type);
}

static void fw_tick(app *a) {
    long now = now_ms();
    if (a->fw_on && (a->working || a->bash.running || strcmp(a->fw_conv, a->conversation) != 0)) {
        fw_stop(a);
    }
    if (!a->fw_on && !a->working && !a->bash.running && !a->quit && a->conversation[0] && now >= a->fw_retry_at) {
        const char *args[] = {"attach", "--session", a->conversation, "--from", "end", "--format", "json", NULL};
        if (spawn_in(a, &a->fw, args, 1) == 0) { /* its stdin is its lifeline: it ends when this does */
            a->fw_on = 1;
            (void)snprintf(a->fw_conv, sizeof a->fw_conv, "%s", a->conversation);
        } else {
            a->fw_retry_at = now + 5000;
        }
    }
    if (a->fw_on) {
        int done = drain(&a->fw);
        char *nl;
        while (a->fw.outbuf.buf && (nl = memchr(a->fw.outbuf.buf, '\n', a->fw.outbuf.len))) {
            size_t used = (size_t)(nl - a->fw.outbuf.buf) + 1;
            *nl = '\0';
            if (a->fw.outbuf.buf[0] == '{') {
                fw_event(a, a->fw.outbuf.buf);
            }
            memmove(a->fw.outbuf.buf, a->fw.outbuf.buf + used, a->fw.outbuf.len - used + 1);
            a->fw.outbuf.len -= used;
        }
        if (a->fw.errbuf.len) { /* attach's notes are not this interface's to show */
            a->fw.errbuf.len = 0;
        }
        if (done) {
            fw_stop(a);
            a->fw_retry_at = now + 2000;
        }
    }
}

/* A message typed here, or Esc, for the request running from elsewhere: through the inbox. */
static int ext_send(app *a, const char *type, const char *msg) {
    const char *args[] = {"send", "--session", a->conversation, type, msg, NULL};
    char *out = NULL;
    int rc = run_sync(a, args, &out);
    free(out);
    if (rc != 0) {
        notice(a, RED, "could not send it to the running request");
        return -1;
    }
    if (!msg) {
        notice(a, DIM, "Asked the running request to stop.");
        return 0;
    }
    commit_user(a, msg);
    for (int i = 0; i < 8; i++) {
        if (!a->ext_sent[i]) {
            a->ext_sent[i] = strdup(msg);
            break;
        }
    }
    return 0;
}

/* ---- loops, monitors and goals --------------------------------------------------------------
 * A wake (pic's word; people see loop, monitor and goal) is a journal row that sends this
 * conversation its prompt when its time comes. This interface reads them every 2 seconds through
 * get_wakes with fire: true, which also fires what is due in the journal and starts its request
 * there; the request shows here through the follower, as any from elsewhere does. */

static long long wk_now(const app *a) { return (long long)now_ms() + a->wk_skew; }

static const char *wk_word(const char *kind) {
    return strcmp(kind, "monitor") == 0 ? "monitor" : strcmp(kind, "goal") == 0 ? "goal" : "loop";
}

static const char *wk_Word(const char *kind) {
    return strcmp(kind, "monitor") == 0 ? "Monitor" : strcmp(kind, "goal") == 0 ? "Goal" : "Loop";
}

static void wk_open(app *a);

/* "3:12" (minutes and seconds) up to an hour, then "2h05m", then "3d", until MS from now. */
static void wk_until(long long ms, char *out, size_t cap) {
    long long sec = ms > 0 ? (ms + 999) / 1000 : 0;
    if (sec < 3600) {
        (void)snprintf(out, cap, "%lld:%02lld", sec / 60, sec % 60);
    } else if (sec < 86400) {
        (void)snprintf(out, cap, "%lldh%02lldm", sec / 3600, sec % 3600 / 60);
    } else {
        (void)snprintf(out, cap, "%lldd", sec / 86400);
    }
}

static void wk_every(long long ms, char *out, size_t cap) {
    if (ms > 0 && ms % 86400000LL == 0) {
        (void)snprintf(out, cap, "%lldd", ms / 86400000LL);
    } else if (ms > 0 && ms % 3600000LL == 0) {
        (void)snprintf(out, cap, "%lldh", ms / 3600000LL);
    } else {
        (void)snprintf(out, cap, "%lldm", ms / 60000LL);
    }
}

/* Whether WORD is an interval as /loop takes one: digits with s, m, h or d after each run ("90s",
 * "5m", "1h30m"). A word that is not stays part of the prompt. */
static int wk_is_every(const char *word, size_t n) {
    size_t i = 0;
    if (!n) {
        return 0;
    }
    while (i < n) {
        size_t d = i;
        while (i < n && word[i] >= '0' && word[i] <= '9') {
            i++;
        }
        if (i == d || i == n || !strchr("smhd", word[i])) {
            return 0;
        }
        i++;
    }
    return 1;
}

/* This conversation's wakes from DATA (get_wakes' answer, or an action's). With TELL, what changed
 * since the last read is said once: a run stopped with Esc paused its loop; one needs a person. */
static void wk_load(app *a, const char *data, int tell) {
    struct app_wake old[8];
    int nold = a->wk_n;
    long long now = jnum(a, data, "$.nowMs");
    memcpy(old, a->wk, sizeof old);
    if (now) {
        a->wk_skew = now - (long long)now_ms();
    }
    a->wk_n = 0;
    for (int i = 0; i < 8; i++) {
        char path[48], *v;
        struct app_wake *w = &a->wk[a->wk_n];
        (void)snprintf(path, sizeof path, "$.wakes[%d].name", i);
        if (!(v = jget(a, data, path))) {
            break;
        }
        memset(w, 0, sizeof *w);
        (void)snprintf(w->name, sizeof w->name, "%s", v);
        free(v);
#define WK_TEXT(field, member)                                                                                         \
    (void)snprintf(path, sizeof path, "$.wakes[%d]." field, i);                                                        \
    if ((v = jget(a, data, path))) {                                                                                   \
        (void)snprintf(w->member, sizeof w->member, "%s", v);                                                         \
        free(v);                                                                                                       \
    }
        WK_TEXT("kind", kind)
        WK_TEXT("state", state)
        WK_TEXT("why", why)
        WK_TEXT("prompt", prompt)
        if (!w->prompt[0]) { /* a monitor: its command */
            WK_TEXT("command", prompt)
        }
#undef WK_TEXT
        (void)snprintf(path, sizeof path, "$.wakes[%d].everyMs", i);
        w->every = jnum(a, data, path);
        (void)snprintf(path, sizeof path, "$.wakes[%d].dueMs", i);
        w->due = jnum(a, data, path);
        (void)snprintf(path, sizeof path, "$.wakes[%d].fires", i);
        w->fires = jnum(a, data, path);
        (void)snprintf(path, sizeof path, "$.wakes[%d].rounds", i);
        w->rounds = jnum(a, data, path);
        (void)snprintf(path, sizeof path, "$.wakes[%d].maxRounds", i);
        w->max_rounds = jnum(a, data, path);
        (void)snprintf(path, sizeof path, "$.wakes[%d].late", i);
        w->late = jnum(a, data, path) != 0;
        (void)snprintf(path, sizeof path, "$.wakes[%d].waiting", i);
        w->waiting = jnum(a, data, path) != 0;
        (void)snprintf(path, sizeof path, "$.wakes[%d].asking", i);
        w->asking = jnum(a, data, path) != 0;
        (void)snprintf(path, sizeof path, "$.wakes[%d].cost", i);
        if ((v = jget(a, data, path))) {
            w->cost = strtod(v, NULL);
            free(v);
        }
        a->wk_n++;
    }
    for (int i = 0; tell && a->wk_seen && i < a->wk_n; i++) {
        const struct app_wake *w = &a->wk[i];
        const char *was = "";
        for (int j = 0; j < nold; j++) {
            if (strcmp(old[j].name, w->name) == 0) {
                was = old[j].state;
            }
        }
        if (strcmp(was, "active") == 0 && strcmp(w->state, "paused") == 0 && strstr(w->why, "during its run")) {
            notice(a, YELLOW, "\xe2\x96\xa0 Stopped. %s %s is paused.  /loop resume %s \xc2\xb7 /loop stop %s", wk_Word(w->kind), w->name,
                   w->name, w->name);
        } else if (w->asking) {
            /* the model asked for it: the person says yes or no, once, in a one-line prompt */
            int seen = 0;
            for (int k = 0; k < 8; k++) {
                seen |= strcmp(a->wk_asked[k], w->name) == 0;
            }
            if (!seen && !a->ov && !a->sp.on && !a->au.on && !a->mp_open) {
                char title[300], every[16];
                for (int k = 0; k < 8; k++) {
                    if (!a->wk_asked[k][0] || k == 7) {
                        _Static_assert(sizeof a->wk_asked[k] == sizeof w->name, "a wake's name fits wk_asked whole");
                        memcpy(a->wk_asked[k], w->name, sizeof a->wk_asked[k]);
                        break;
                    }
                }
                wk_every(w->every, every, sizeof every);
                if (strcmp(w->kind, "goal") == 0) {
                    (void)snprintf(title, sizeof title, "The model wants to start goal %s: '%.120s'.", w->name, w->prompt);
                } else {
                    (void)snprintf(title, sizeof title, "The model wants to start loop %s: every %s '%.120s'.", w->name, every, w->prompt);
                }
                ov_open(a, OV_APPROVE, title, "y start \xc2\xb7 n no \xc2\xb7 esc later (/loop approve or decline it)");
                ov_add(a, "Yes, start it", "yes", 0);
                ov_add(a, "No", "no", 0);
                ov_refilter(a);
                a->ov_data = strdup(w->name);
                term_status_set(a, "blocked", "permission", title);
                done_signal_for(a, a->turn_t0, "approval needed");
            }
        } else if (strcmp(w->state, "needs") == 0 && strcmp(was, "needs") != 0) {
            notice(a, YELLOW, "\xe2\x96\xa0 %s %s needs you: %s.  /loop resume %s \xc2\xb7 /loop stop %s", wk_Word(w->kind), w->name,
                   w->why, w->name, w->name);
        }
    }
    a->wk_seen = 1;
}

/* get_wakes for this conversation; FIRE fires what is due in the journal first. */
static void wk_refresh(app *a, int fire, int tell) {
    char *m = cl_member("session", a->conversation), members[200], *data;
    (void)snprintf(members, sizeof members, "%s%s", m ? m : "\"session\":\"\"", fire ? ",\"fire\":true" : "");
    free(m);
    a->wk_at = now_ms();
    if (strcmp(a->wk_conv, a->conversation) != 0) { /* another conversation: its list is not news */
        (void)snprintf(a->wk_conv, sizeof a->wk_conv, "%s", a->conversation);
        a->wk_n = 0;
        a->wk_seen = 0;
    }
    if ((data = cl_ask("get_wakes", members, NULL, 0))) {
        wk_load(a, data, tell);
        free(data);
    }
}

/* ---- asks: a question the conversation waits on a person for (get_asks, answer_ask) ---------- */

/* The person's answer to ask ID: VALUE is JSON. */
static void ask_answer(app *a, const char *id, const char *value) {
    char err[PIC_ERR_CAP] = "", *members, *data, *state;
    size_t n = strlen(id) + strlen(value) + 48;
    if (!(members = malloc(n))) {
        return;
    }
    (void)snprintf(members, n, "\"ask\":\"%s\",\"value\":%s,\"by\":\"terminal\"", id, value);
    data = cl_ask("answer_ask", members, err, sizeof err);
    free(members);
    if (!data) {
        notice(a, RED, "question %s: %s", id, err);
        return;
    }
    state = jget(a, data, "$.result");
    if (state && strcmp(state, "expired") == 0) {
        notice(a, YELLOW, "question %s was not answered in time", id);
    } else if (state && strcmp(state, "already_answered") == 0) {
        char *by = jget(a, data, "$.standing.answeredBy");
        notice(a, YELLOW, "question %s was answered already%s%s", id, by ? " by " : "", by ? by : "");
        free(by);
    } else {
        notice(a, DIM, "answered");
    }
    free(state);
    free(data);
    a->ask_at = 0;
}

/* The asks of this conversation, every 2 s: one not put to the person here yet opens OV_ASK when
 * nothing else is open. A loop's or goal's OK has its own prompt (OV_APPROVE). */
static void ask_tick(app *a) {
    char *m, *data, path[64];
    if (now_ms() - a->ask_at < 2000 || !a->conversation[0] || a->ov || a->sp.on || a->au.on || a->mp_open) {
        return;
    }
    a->ask_at = now_ms();
    m = cl_member("session", a->conversation);
    data = m ? cl_ask("get_asks", m, NULL, 0) : NULL;
    free(m);
    if (!data) {
        return;
    }
    { /* the conversation's permission mode comes with its asks, for the footer; a phone may change it */
        char *mode = jget(a, data, "$.permissionMode");
        if (mode) { /* a reply without it (an older pic's) keeps what the footer shows */
            (void)snprintf(a->perm, sizeof a->perm, "%s", mode);
            (void)snprintf(a->perm_conv, sizeof a->perm_conv, "%s", a->conversation);
        }
        free(mode);
    }
    for (int i = 0; i < 100; i++) {
        char *id, *kind, *title, *wake, *body;
        int seen = 0;
        (void)snprintf(path, sizeof path, "$.asks[%d].id", i);
        if (!(id = jget(a, data, path))) {
            break;
        }
        (void)snprintf(path, sizeof path, "$.asks[%d].wake", i);
        wake = jget(a, data, path);
        for (int k = 0; k < 16; k++) {
            seen |= strcmp(a->ask_shown[k], id) == 0;
        }
        if (wake || seen) {
            free(wake);
            free(id);
            continue;
        }
        memmove(a->ask_shown + 1, a->ask_shown, 15 * sizeof a->ask_shown[0]);
        (void)snprintf(a->ask_shown[0], sizeof a->ask_shown[0], "%s", id);
        (void)snprintf(path, sizeof path, "$.asks[%d].kind", i);
        kind = jget(a, data, path);
        (void)snprintf(path, sizeof path, "$.asks[%d].title", i);
        title = jget(a, data, path);
        (void)snprintf(path, sizeof path, "$.asks[%d].body", i);
        body = jget(a, data, path);
        (void)snprintf(a->ask_kind, sizeof a->ask_kind, "%s", kind ? kind : "");
        {
            char head[300];
            (void)snprintf(head, sizeof head, "%.150s%s%.140s", title ? title : "", body ? ": " : "", body ? body : "");
            ov_open(a, OV_ASK, head,
                    strcmp(a->ask_kind, "confirm") == 0  ? "y yes \xc2\xb7 n no \xc2\xb7 esc later (pic answer, or the phone)"
                    : strcmp(a->ask_kind, "select") == 0 ? "type to filter \xc2\xb7 enter choose \xc2\xb7 esc later (pic answer, or the phone)"
                                                         : "type the answer \xc2\xb7 enter send \xc2\xb7 esc later (pic answer, or the phone)");
        }
        if (strcmp(a->ask_kind, "confirm") == 0) {
            ov_add(a, "Yes", "true", 0);
            ov_add(a, "No", "false", 0);
        } else if (strcmp(a->ask_kind, "select") == 0) {
            for (int o = 0; o < 32; o++) {
                char *opt, *quoted;
                (void)snprintf(path, sizeof path, "$.asks[%d].options[%d].label", i, o);
                if (!(opt = jget(a, data, path))) {
                    break;
                }
                quoted = cl_member("v", opt); /* "v":"OPTION": the option as JSON after the colon */
                ov_add(a, opt, quoted ? quoted + 4 : opt, 0);
                free(quoted);
                free(opt);
            }
        }
        ov_refilter(a);
        a->ov_data = strdup(id);
        {
            const char *bkind = (kind && strcmp(kind, "select") == 0 && title &&
                                 (strstr(title, "Allow") || strstr(title, "permission") || strstr(title, "Permission")))
                                    ? "permission"
                                    : "question";
            term_status_set(a, "blocked", bkind, title && *title ? title : "input needed");
            done_signal_for(a, a->turn_t0, strcmp(bkind, "permission") == 0 ? "permission required" : "input needed");
        }
        free(kind);
        free(title);
        free(body);
        free(id);
        break;
    }
    free(data);
}

static void wk_tick(app *a) {
    /* every 2 s while this conversation has loops (the footer counts down); else every 15 s, which is
     * how soon another conversation's due loop fires here when nothing else is open */
    if (now_ms() - a->wk_at >= (a->wk_n ? 2000 : 15000) || strcmp(a->wk_conv, a->conversation) != 0) {
        wk_refresh(a, 1, 1);
        if (a->ov == OV_WAKES) {
            int sel = a->ov_sel;
            wk_open(a);
            a->ov_sel = sel < (int)a->ov_m ? sel : 0;
        }
    }
}

/* The footer's words for the wakes: the next active one and when, how many, what they spent. */
static void wk_mark(const app *a, char *out, size_t cap) {
    const struct app_wake *next = NULL;
    double cost = 0;
    int active = 0;
    char when[64]; /* whole: "not firing: open pic or turn on remote control" */
    out[0] = '\0';
    for (int i = 0; i < a->wk_n; i++) {
        cost += a->wk[i].cost;
        if (strcmp(a->wk[i].state, "active") == 0) {
            active++;
            /* the loop due soonest; a monitor, which has no time, only when there is no loop */
            if (!next || (strcmp(next->kind, "loop") != 0 && strcmp(a->wk[i].kind, "loop") == 0) ||
                (strcmp(next->kind, "loop") == 0 && strcmp(a->wk[i].kind, "loop") == 0 && a->wk[i].due < next->due)) {
                next = &a->wk[i];
            }
        }
    }
    if (!a->wk_n) {
        return;
    }
    if (!next && a->wk_n == 1) {
        (void)snprintf(out, cap, "%s %s %s", wk_word(a->wk[0].kind), a->wk[0].name, a->wk[0].asking ? "waits for your OK" : a->wk[0].state);
    } else if (!next) {
        (void)snprintf(out, cap, "%d loops paused", a->wk_n);
    } else {
        if (strcmp(next->kind, "monitor") == 0) {
            (void)snprintf(when, sizeof when, next->waiting ? "running" : "watching");
        } else if (strcmp(next->kind, "goal") == 0) {
            (void)snprintf(when, sizeof when, "round %lld of %lld", next->rounds, next->max_rounds);
        } else if (next->late) {
            (void)snprintf(when, sizeof when, "not firing: open pic or turn on remote control");
        } else if (next->waiting || next->due <= wk_now(a)) {
            (void)snprintf(when, sizeof when, "running");
        } else {
            char t[16];
            wk_until(next->due - wk_now(a), t, sizeof t);
            (void)snprintf(when, sizeof when, "in %s", t);
        }
        if (active == 1) {
            (void)snprintf(out, cap, "%s %s %s", wk_word(next->kind), next->name, when);
        } else {
            (void)snprintf(out, cap, "%d running on their own \xc2\xb7 %s %s", active, next->name, when);
        }
    }
    if (cost >= 0.005) {
        size_t n = strlen(out);
        (void)snprintf(out + n, cap - n, " \xc2\xb7 $%.2f", cost);
    }
}

/* The list: /loop, /stop. p pauses, r resumes, s stops the chosen one; a pauses them all. */
static void wk_open(app *a) {
    double cost = 0;
    char title[160];
    for (int i = 0; i < a->wk_n; i++) {
        cost += a->wk[i].cost;
    }
    (void)snprintf(title, sizeof title, "Running on their own");
    if (cost >= 0.005) {
        (void)snprintf(title, sizeof title, "Running on their own   $%.2f spent", cost);
    }
    ov_open(a, OV_WAKES, title, "p pause \xc2\xb7 r resume \xc2\xb7 s stop \xc2\xb7 a pause all \xc2\xb7 y/n answer the model \xc2\xb7 esc close");
    for (int i = 0; i < a->wk_n; i++) {
        const struct app_wake *w = &a->wk[i];
        char row[320], every[16], when[64];
        wk_every(w->every, every, sizeof every);
        if (strcmp(w->kind, "monitor") == 0) {
            (void)snprintf(every, sizeof every, "line");
        } else if (strcmp(w->kind, "goal") == 0) {
            (void)snprintf(every, sizeof every, "round");
        }
        if (strcmp(w->state, "active") != 0) {
            (void)snprintf(when, sizeof when, "%s%s%s", w->state, w->why[0] ? ": " : "", w->why);
        } else if (strcmp(w->kind, "monitor") == 0) {
            (void)snprintf(when, sizeof when, w->waiting ? "running" : "watching");
        } else if (strcmp(w->kind, "goal") == 0) {
            (void)snprintf(when, sizeof when, "round %lld of %lld", w->rounds, w->max_rounds);
        } else if (w->late) {
            (void)snprintf(when, sizeof when, "not firing");
        } else if (w->waiting || w->due <= wk_now(a)) {
            (void)snprintf(when, sizeof when, "running");
        } else {
            char t[16];
            wk_until(w->due - wk_now(a), t, sizeof t);
            (void)snprintf(when, sizeof when, "next %s", t);
        }
        (void)snprintf(row, sizeof row, "%-4s %-7s every %-4s %-22s %3lld runs  $%.2f  %s", w->name, wk_word(w->kind), every, when,
                       w->fires, w->cost, w->prompt);
        ov_add(a, row, w->name, 0);
    }
    ov_refilter(a);
}

/* The person's answer to a loop or goal the model asked for. */
static void wk_decide(app *a, const char *name, int yes) {
    char err[PIC_ERR_CAP] = "", *m = cl_member("id", name), *data = cl_ask(yes ? "approve_wake" : "decline_wake", m ? m : "", err, sizeof err);
    free(m);
    if (!data) {
        notice(a, RED, "%s: %s", name, err);
        return;
    }
    wk_load(a, data, 0);
    free(data);
    a->wk_at = 0; /* approved: its first run, at the next tick */
    notice(a, DIM, yes ? "%s approved: it starts now." : "%s declined: it will not run.", name);
}

/* p, r, s on the list's chosen row; a for all of them. */
static void wk_key(app *a, char c) {
    const char *type = c == 'p' ? "pause_wake" : c == 'r' ? "resume_wake" : c == 's' ? "stop_wake" : c == 'a' ? "pause_wakes"
                       : c == 'y' ? "approve_wake" : c == 'n' ? "decline_wake" : NULL;
    char err[PIC_ERR_CAP] = "", *data, *m;
    int sel = a->ov_sel;
    if (!type || (c != 'a' && !a->ov_m)) {
        return;
    }
    m = c == 'a' ? cl_member("session", a->conversation) : cl_member("id", a->ov_id[a->ov_order[a->ov_sel]]);
    data = cl_ask(type, m ? m : "", err, sizeof err);
    free(m);
    if (!data) {
        notice(a, RED, "%s", err);
        return;
    }
    wk_load(a, data, 0);
    free(data);
    if (!a->wk_n) {
        ov_free(a);
        notice(a, DIM, "no loops in this conversation now");
        return;
    }
    wk_open(a);
    a->ov_sel = sel < (int)a->ov_m ? sel : 0;
}

/* /loop [EVERY] PROMPT, /loop pause|resume|stop ID, and /loop alone (the list). */
static void wk_command(app *a, const char *arg) {
    const char *sp = strchr(arg, ' ');
    size_t first = sp ? (size_t)(sp - arg) : strlen(arg);
    char err[PIC_ERR_CAP] = "", *data;
    if (!*arg) {
        wk_refresh(a, 0, 0);
        if (!a->wk_n) {
            notice(a, DIM, "no loops in this conversation: /loop 5m PROMPT starts one");
        } else {
            wk_open(a);
        }
        return;
    }
    if (sp && !strchr(sp + 1, ' ') && sp[1] &&
        ((first == 7 && (strncmp(arg, "approve", 7) == 0 || strncmp(arg, "decline", 7) == 0)))) {
        char name[32];
        (void)snprintf(name, sizeof name, "%s", sp + 1);
        wk_decide(a, name, arg[0] == 'a');
        return;
    }
    if (sp && !strchr(sp + 1, ' ') && sp[1] &&
        ((first == 5 && strncmp(arg, "pause", 5) == 0) || (first == 6 && strncmp(arg, "resume", 6) == 0) ||
         (first == 4 && strncmp(arg, "stop", 4) == 0))) {
        const char *type = arg[0] == 'p' ? "pause_wake" : arg[0] == 'r' ? "resume_wake" : "stop_wake";
        char *m = cl_member("id", sp + 1);
        data = cl_ask(type, m ? m : "", err, sizeof err);
        free(m);
        if (!data) {
            notice(a, RED, "%s: %s", sp + 1, err);
            return;
        }
        wk_load(a, data, 0);
        free(data);
        notice(a, DIM, "%s %s", sp + 1, arg[0] == 'p' ? "is paused" : arg[0] == 'r' ? "runs again" : "has ended");
        return;
    }
    {
        int every = sp && sp[1] && wk_is_every(arg, first);
        char ev[24] = "", *m1, *m2, *m3 = NULL, members[16384];
        if (every) {
            (void)snprintf(ev, sizeof ev, "%.*s", (int)first, arg);
        }
        m1 = cl_member("prompt", every ? sp + 1 : arg);
        m2 = cl_member("every", every ? ev : NULL);
        if (a->conversation[0]) {
            m3 = cl_member("session", a->conversation);
        }
        (void)snprintf(members, sizeof members, "%s,%s%s%s", m1 ? m1 : "", m2 ? m2 : "", m3 ? "," : "", m3 ? m3 : "");
        free(m1);
        free(m2);
        free(m3);
        if (!(data = cl_ask("create_wake", members, err, sizeof err))) {
            notice(a, RED, "%s", err);
            return;
        }
    }
    {
        char *sid = jget(a, data, "$.session"), *name = jget(a, data, "$.wake.name"), every[16], tokens[48] = "";
        wk_every(jnum(a, data, "$.wake.everyMs"), every, sizeof every);
        if (sid && !a->conversation[0]) { /* a loop in a new conversation: this is it now */
            (void)snprintf(a->conversation, sizeof a->conversation, "%s", sid);
        }
        if (a->context > 0) {
            (void)snprintf(tokens, sizeof tokens, " \xc2\xb7 about %lldk tokens a run", (a->context + 999) / 1000);
        }
        notice(a, DIM, "\xe2\x97\x8f loop %s every %s \xc2\xb7 first run now%s \xc2\xb7 ends in 7 days", name ? name : "?", every, tokens);
        notice(a, DIM, "  fires while pic is open here or pic remote runs \xc2\xb7 Esc during its run pauses it \xc2\xb7 /loop lists it");
        wk_load(a, data, 0);
        a->wk_at = 0; /* the first run: at the next tick */
        free(sid);
        free(name);
        free(data);
    }
}

/* /monitor [--done] [--restart] COMMAND: each new line of COMMAND's output wakes this conversation
 * (--done: once, when it exits). */
static void wk_monitor(app *a, const char *arg) {
    int done = 0, restart = 0;
    char err[PIC_ERR_CAP] = "", *data, *m1, *m2 = NULL, members[16384];
    for (;;) {
        if (strncmp(arg, "--done ", 7) == 0) {
            done = 1;
            arg += 7;
        } else if (strncmp(arg, "--restart ", 10) == 0) {
            restart = 1;
            arg += 10;
        } else {
            break;
        }
        while (*arg == ' ') {
            arg++;
        }
    }
    if (!*arg) {
        notice(a, RED, "/monitor needs a command: /monitor tail -f log/app.log | grep --line-buffered ERROR");
        return;
    }
    m1 = cl_member("command", arg);
    if (a->conversation[0]) {
        m2 = cl_member("session", a->conversation);
    }
    (void)snprintf(members, sizeof members, "\"kind\":\"monitor\",%s%s%s%s%s", m1 ? m1 : "", m2 ? "," : "", m2 ? m2 : "",
                   done ? ",\"done\":true" : "", restart ? ",\"restart\":true" : "");
    free(m1);
    free(m2);
    if (!(data = cl_ask("create_wake", members, err, sizeof err))) {
        notice(a, RED, "%s", err);
        return;
    }
    {
        char *sid = jget(a, data, "$.session"), *name = jget(a, data, "$.wake.name");
        if (sid && !a->conversation[0]) {
            (void)snprintf(a->conversation, sizeof a->conversation, "%s", sid);
        }
        notice(a, DIM, "\xe2\x97\x8f monitor %s \xc2\xb7 %s \xc2\xb7 ends in 7 days or when the command does", name ? name : "?",
               done ? "wakes this conversation once, when the command exits" : "each new line wakes this conversation");
        notice(a, DIM, "  runs while pic is open here or pic remote runs \xc2\xb7 Esc during its run pauses it \xc2\xb7 /loop lists it");
        wk_load(a, data, 0);
        a->wk_at = 0;
        free(sid);
        free(name);
        free(data);
    }
}

/* /goal CONDITION [--check CMD]: rounds until it is true (the check exits 0, or the model says so);
 * /goal pause, resume, clear on the conversation's goal; /goal alone, the list. */
static void wk_goal(app *a, const char *arg) {
    const char *goal = NULL, *chk;
    char err[PIC_ERR_CAP] = "", *data, cond[8192], check[4096] = "";
    for (int i = 0; i < a->wk_n; i++) {
        if (strcmp(a->wk[i].kind, "goal") == 0) {
            goal = a->wk[i].name;
        }
    }
    if (!*arg) {
        wk_command(a, "");
        return;
    }
    if (strcmp(arg, "pause") == 0 || strcmp(arg, "resume") == 0 || strcmp(arg, "clear") == 0 || strcmp(arg, "approve") == 0 ||
        strcmp(arg, "decline") == 0) {
        char line[64];
        if (!goal) {
            notice(a, RED, "this conversation has no goal: /goal CONDITION starts one");
            return;
        }
        (void)snprintf(line, sizeof line, "%s %s", arg[0] == 'c' ? "stop" : arg, goal);
        wk_command(a, line);
        return;
    }
    (void)snprintf(cond, sizeof cond, "%s", arg);
    if ((chk = strstr(arg, " --check ")) != NULL) {
        size_t n = (size_t)(chk - arg);
        const char *c = chk + 9;
        size_t cl;
        cond[n < sizeof cond ? n : sizeof cond - 1] = '\0';
        while (*c == ' ') {
            c++;
        }
        cl = strlen(c);
        if (cl >= 2 && (c[0] == '"' || c[0] == '\'') && c[cl - 1] == c[0]) { /* a quoted command */
            (void)snprintf(check, sizeof check, "%.*s", (int)(cl - 2), c + 1);
        } else {
            (void)snprintf(check, sizeof check, "%s", c);
        }
    }
    {
        char *m1 = cl_member("prompt", cond), *m2 = check[0] ? cl_member("check", check) : NULL, *m3 = NULL, members[16384];
        if (a->conversation[0]) {
            m3 = cl_member("session", a->conversation);
        }
        (void)snprintf(members, sizeof members, "\"kind\":\"goal\",%s%s%s%s%s", m1 ? m1 : "", m2 ? "," : "", m2 ? m2 : "", m3 ? "," : "",
                       m3 ? m3 : "");
        free(m1);
        free(m2);
        free(m3);
        if (!(data = cl_ask("create_wake", members, err, sizeof err))) {
            notice(a, RED, "%s", err);
            return;
        }
    }
    {
        char *sid = jget(a, data, "$.session"), *name = jget(a, data, "$.wake.name");
        long long rounds = jnum(a, data, "$.wake.maxRounds");
        if (sid && !a->conversation[0]) {
            (void)snprintf(a->conversation, sizeof a->conversation, "%s", sid);
        }
        if (check[0]) {
            notice(a, DIM, "\xe2\x97\x8f goal %s \xc2\xb7 checked with %s after each round \xc2\xb7 stops at %lld rounds or 3 with no progress",
                   name ? name : "?", check, rounds);
        } else {
            notice(a, DIM, "\xe2\x97\x8f goal %s \xc2\xb7 ends when the model says it is met (not checked) \xc2\xb7 stops at %lld rounds or 3 with no progress",
                   name ? name : "?", rounds);
        }
        notice(a, DIM, "  round 1 now \xc2\xb7 Esc during a round pauses it \xc2\xb7 /goal pause, resume, clear");
        wk_load(a, data, 0);
        a->wk_at = 0;
        free(sid);
        free(name);
        free(data);
    }
}

/* /stop: every loop, monitor and goal of this conversation paused, and the list. */
static void wk_stop_all(app *a) {
    char err[PIC_ERR_CAP] = "", *m = cl_member("session", a->conversation), *data = cl_ask("pause_wakes", m ? m : "", err, sizeof err);
    long long n;
    free(m);
    if (!data) {
        notice(a, RED, "%s", err);
        return;
    }
    n = jnum(a, data, "$.paused");
    wk_load(a, data, 0);
    free(data);
    if (!a->wk_n) {
        notice(a, DIM, "nothing runs on its own here: no loops, monitors or goals");
        return;
    }
    notice(a, DIM, "\xe2\x96\xa0 Paused %lld. r on a row resumes it.", n);
    wk_open(a);
}

/* A key while pairing: c/l copy during offer; y or n once the 6-digit code is up; Esc cancels. */
static void rc_pair_key(app *a, char c) {
    if (a->rc_stage == RC_CODE && (c == 'y' || c == 'Y' || c == 'n' || c == 'N')) {
        const char *say = c == 'y' || c == 'Y' ? "y\n" : "n\n";
        if (a->rc_child.in >= 0 && write(a->rc_child.in, say, 2) != 2) {
            (void)kill(a->rc_child.pid, SIGTERM);
        }
        a->rc_stage = RC_ANSWERED;
        a->rc_copy_msg[0] = '\0';
        rc_render(a);
    } else if (a->rc_stage == RC_OFFER && a->rc_url[0] && !a->rc_cancel_ms) {
        if ((c == 'c' || c == 'C') && a->rc_pair_code[0]) {
            int how = copy_text(a->rc_pair_code);
            if (how == COPY_NATIVE) {
                (void)snprintf(a->rc_copy_msg, sizeof a->rc_copy_msg, "Copied %s to clipboard", a->rc_pair_code);
            } else if (how == COPY_TERMINAL) {
                (void)snprintf(a->rc_copy_msg, sizeof a->rc_copy_msg, "Sent %s to terminal clipboard", a->rc_pair_code);
            } else {
                (void)snprintf(a->rc_copy_msg, sizeof a->rc_copy_msg, "Could not copy code");
            }
            rc_render(a);
        } else if (c == 'l' || c == 'L' || ((c == 'c' || c == 'C') && !a->rc_pair_code[0])) {
            int how = copy_text(a->rc_url);
            (void)snprintf(a->rc_copy_msg, sizeof a->rc_copy_msg, "%s",
                           how == COPY_NATIVE     ? "Copied pairing link to clipboard"
                           : how == COPY_TERMINAL ? "Sent pairing link to terminal clipboard"
                                                  : "Could not copy pairing link");
            rc_render(a);
        }
    }
}

/* /share: the page goes to the artifact publisher or a secret gist (share.h), after a yes. */
static void share_confirm(app *a) {
    const char *args[] = {"export", "--html", a->conversation, "-", NULL};
    char *html = NULL;
    if (run_sync(a, args, &html) != 0 || !html || !*html) {
        free(html);
        notice(a, RED, "could not build the page to share");
        return;
    }
    char what[256];
    size_t n = strlen(html);
    if (n >= 1024 * 1024) {
        (void)snprintf(what, sizeof what, "%.1f MB", (double)n / (1024.0 * 1024.0));
    } else {
        (void)snprintf(what, sizeof what, "%zu KB", (n + 1023) / 1024);
    }
    char msg[640], *where = NULL, *dest = NULL;
    const char *where_args[] = {"share", "--where", NULL};
    int artifacts = 0;
    if (run_sync(a, where_args, &where) == 0 && where && strncmp(where, "artifacts", 9) == 0) {
        artifacts = 1;
    }
    if (artifacts) {
        where[strcspn(where, "\n")] = '\0';
        if (where[9] == ' ' && where[10]) {
            dest = strdup(where + 10);
        }
        (void)snprintf(msg, sizeof msg,
                       "The whole conversation, %s as one HTML page, leaves this machine for the artifact publisher at %s. Nothing is sent unless you say yes.",
                       what, dest ? dest : "(no address set: pic settings artifactsUrl)");
    } else {
        (void)snprintf(msg, sizeof msg,
                       "The whole conversation, %s as one HTML page, leaves this machine for gist.github.com through the gh command. Nothing is sent unless you say yes.",
                       what);
    }
    free(where);
    ov_open(a, OV_SHARE, artifacts ? "Share this conversation to the artifact publisher?  (y/N)" : "Share this conversation as a secret GitHub gist?  (y/N)", msg);
    ov_add(a, "No, keep it here", "no", 0);
    ov_add(a, artifacts ? "Yes, publish it" : "Yes, create the gist", "yes", 0);
    ov_refilter(a);
    a->ov_data = html;
    a->ov_artifacts = artifacts;
    free(a->ov_dest); /* what the overlay named is what the upload uses */
    a->ov_dest = dest;
}

static void share_run(app *a) {
    const char *argv[] = {"gh", "gist", "create", "-", NULL};
    char *html = a->ov_data, *out = NULL, *dest = a->ov_dest;
    int artifacts = a->ov_artifacts;
    a->ov_data = NULL;
    a->ov_dest = NULL;
    ov_free(a);
    if (artifacts) {
        const char *share[] = {a->o->self, "share", "--to", dest ? dest : "", "--yes", NULL};
        notice(a, DIM, "Sharing to %s ... (gives up after 30 seconds)", dest ? dest : "the artifact publisher");
        draw(a);
        if (run_piped(share, html, &out, 1, 30) == 0 && out && *out) {
            out[strcspn(out, "\n")] = '\0';
            notice(a, DIM, "shared to the artifact publisher: %s", out);
        } else {
            out = out ? out : strdup("");
            out[strcspn(out, "\n")] = '\0';
            notice(a, RED, "could not share: %s", out && *out ? out + (strncmp(out, "pic: share: ", 12) == 0 ? 12 : 0) : "pic share failed");
        }
        free(out);
        free(html);
        free(dest);
        return;
    }
    free(dest);
    if (run_piped(argv, html, &out, 0, 0) == 0 && out && *out) {
        out[strcspn(out, "\n")] = '\0';
        notice(a, DIM, "shared as a secret gist (only people with the link can open it): %s", out);
    } else {
        notice(a, RED, "gh could not create the gist (is gh installed and logged in?)");
    }
    free(out);
    free(html);
}

/* Enter on the chosen row. */
static void ov_enter(app *a) {
    int row = a->ov_m ? (int)a->ov_order[a->ov_sel] : -1;
    char id[200];
    if (a->ov == OV_ASK && (row >= 0 || strcmp(a->ask_kind, "input") == 0)) {
        char ask[24], *value = NULL;
        (void)snprintf(ask, sizeof ask, "%s", a->ov_data ? a->ov_data : "0");
        if (strcmp(a->ask_kind, "input") == 0) {
            char *m = cl_member("v", a->ov_filter);
            value = m ? strdup(m + 4) : NULL;
            free(m);
        } else {
            value = strdup(a->ov_id[row]);
        }
        ov_free(a);
        if (value) {
            ask_answer(a, ask, value);
        }
        free(value);
        return;
    }
    if (row < 0) {
        return;
    }
    if (a->ov == OV_FORK) {
        fork_go(a);
        return;
    }
    if (a->ov == OV_WAKES) {
        ov_free(a);
        return;
    }
    if (a->ov == OV_APPROVE) {
        char name[16];
        (void)snprintf(name, sizeof name, "%s", a->ov_data ? a->ov_data : "");
        ov_free(a);
        wk_decide(a, name, row == 0); /* "Yes, start it" is the first row */
        return;
    }
    if (a->ov == OV_REWIND) {
        rewind_choose(a);
        return;
    }
    if ((a->ov == OV_REWIND_MODE || a->ov == OV_REWIND_CONFIRM) && strcmp(a->ov_id[row], "cancel") != 0) {
        (void)snprintf(id, sizeof id, "%s", a->ov_id[row]);
        rewind_go(a, id, a->ov == OV_REWIND_CONFIRM);
        return;
    }
    if (a->ov == OV_REWIND_MODE || a->ov == OV_REWIND_CONFIRM) {
        ov_free(a);
        return;
    }
    (void)snprintf(id, sizeof id, "%s", a->ov_id[row]);
    switch (a->ov) {
    case OV_SCOPED:
        a->ov_on[row] = (unsigned char)!a->ov_on[row];
        break;
    case OV_THINKING:
        ov_free(a);
        set_level(a, id);
        break;
    case OV_THEME:
        a->theme_cli[0] = '\0';
        (void)cl_setting_set("theme", id);
        theme_use(a, id);
        ov_free(a);
        notice(a, DIM, "theme: %s", id);
        break;
    case OV_TREE:
        tree_enter(a);
        break;
    case OV_SUMMARY:
        ov_free(a);
        if (strcmp(id, "custom") == 0) {
            a->branch_custom = 1;
            notice(a, DIM, "Custom summarization instructions: type them and press enter (esc goes back)");
        } else {
            tree_go(a, strcmp(id, "summarize") == 0, NULL);
        }
        break;
    case OV_TRUST:
        ov_free(a);
        trust_save(a, strcmp(id, "yes") == 0);
        break;
    case OV_LOGIN: {
        char provider[64];
        (void)snprintf(provider, sizeof provider, "%s", a->ov_data ? a->ov_data : "");
        ov_free(a);
        login_begin(a, provider, strcmp(id, "oauth") == 0);
        break;
    }
    case OV_LOGIN_PROVIDER:
        ov_free(a);
        if (pic_cred_oauth_label(id)) {
            login_open(a, id, "Signing in stores the subscription's tokens, sealed, in ~/.pic/pic.sqlite.");
        } else {
            login_begin(a, id, 0);
        }
        break;
    case OV_REMOTE:
        if (a->rc_pairing) {
            rc_cancel(a);
        } else {
            ov_free(a);
        }
        break;
    default: /* OV_SHARE */
        if (strcmp(id, "yes") == 0) {
            share_run(a);
        } else {
            ov_free(a);
            notice(a, DIM, "not shared");
        }
        break;
    }
}

static void rc_url_host(const char *url, char *out, size_t cap) {
    const char *p = strstr(url, "://");
    size_t n;
    p = p ? p + 3 : url;
    n = strcspn(p, "/?#");
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, p, n);
    out[n] = '\0';
}

static void rc_seg_add(app_text *t, size_t *used, size_t cap, const char *style, const char *s) {
    size_t fit;
    if (!s || !*s || *used >= cap) {
        return;
    }
    fit = tui_fit(s, strlen(s), cap - *used);
    if (!fit) {
        return;
    }
    if (style && *style) {
        (void)text_add(t, style, strlen(style));
    }
    (void)text_add(t, s, fit);
    if (style && *style) {
        (void)text_add(t, RESET, strlen(RESET));
    }
    *used += tui_width(s, fit);
}

static void rc_add_link_lines(tui_lines *tail, const char *link, int ncols) {
    size_t cols = ncols > 2 ? (size_t)ncols : 2, left = strlen(link);
    for (const char *l = link; left > 0;) {
        size_t take = tui_fit(l, left, cols);
        app_text t = {NULL, 0, 0};
        take = take ? take : left;
        (void)text_add(&t, l, take);
        (void)text_add(&t, RESET, strlen(RESET));
        if (take < left) {
            (void)text_add(&t, TUI_ROW_WRAPS, strlen(TUI_ROW_WRAPS));
        }
        (void)tui_lines_add(tail, t.buf, t.len);
        free(t.buf);
        l += take;
        left -= take;
    }
}

static void rc_pair_panel_row(const app *a, const char *host, int has_code, int row, app_text *t, size_t *used,
                              size_t cap) {
    if (has_code) {
        switch (row) {
        case 0:
            rc_seg_add(t, used, cap, CYAN, "1.");
            rc_seg_add(t, used, cap, "", " Scan with your phone's camera");
            break;
        case 1:
            rc_seg_add(t, used, cap, DIM, "   or open ");
            rc_seg_add(t, used, cap, DIM, host);
            break;
        case 3:
            rc_seg_add(t, used, cap, CYAN, "2.");
            rc_seg_add(t, used, cap, "", " Or enter this code on your phone:");
            break;
        case 4:
            rc_seg_add(t, used, cap, CYAN,
                       "   \xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                       "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                       "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x90");
            break;
        case 5:
            rc_seg_add(t, used, cap, CYAN, "   \xe2\x94\x82   ");
            rc_seg_add(t, used, cap, BOLD, a->rc_pair_code);
            rc_seg_add(t, used, cap, CYAN, "   \xe2\x94\x82");
            break;
        case 6:
            rc_seg_add(t, used, cap, CYAN,
                       "   \xe2\x94\x94\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                       "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                       "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x98");
            break;
        case 7:
            rc_seg_add(t, used, cap, DIM, "   Good once, for 10 min");
            break;
        case 9:
            rc_seg_add(t, used, cap, CYAN, "3.");
            rc_seg_add(t, used, cap, "", " Confirm the 6 digits here");
            break;
        case 10:
            rc_seg_add(t, used, cap, DIM, "   Waiting for phone\xe2\x80\xa6");
            break;
        default:
            break;
        }
    } else {
        switch (row) {
        case 0:
            rc_seg_add(t, used, cap, CYAN, "1.");
            rc_seg_add(t, used, cap, "", " Scan with your phone's camera");
            break;
        case 1:
            rc_seg_add(t, used, cap, DIM, "   or open the link below (10 min)");
            break;
        case 3:
            rc_seg_add(t, used, cap, CYAN, "2.");
            rc_seg_add(t, used, cap, "", " Confirm the 6 digits here");
            break;
        case 4:
            rc_seg_add(t, used, cap, DIM, "   Waiting for phone\xe2\x80\xa6");
            break;
        default:
            break;
        }
    }
}

static void rc_pair_lines(app *a, tui_lines *tail) {
    size_t cap = a->cols > 2 ? (size_t)a->cols : 2;
    if (a->rc_cancel_ms) {
        add_fit(tail, DIM, "  Cancelling\xe2\x80\xa6", a->cols);
        return;
    }
    if (a->rc_stage == RC_ANSWERED) {
        add_fit(tail, DIM, "  Telling the phone\xe2\x80\xa6", a->cols);
        return;
    }
    if (a->rc_stage == RC_CODE) {
        app_text t = {NULL, 0, 0};
        size_t used = 0;
        if (a->rows >= 14) {
            (void)tui_lines_add(tail, "", 0);
        }
        rc_seg_add(&t, &used, cap, "", "  Pair \"");
        rc_seg_add(&t, &used, cap, BOLD, a->rc_name);
        rc_seg_add(&t, &used, cap, "", "\"?");
        (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
        free(t.buf);
        (void)tui_lines_add(tail, "", 0);
        add_fit(tail, CYAN,
                "    \xe2\x94\x8c\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x90",
                a->cols);
        t = (app_text){NULL, 0, 0};
        used = 0;
        rc_seg_add(&t, &used, cap, CYAN, "    \xe2\x94\x82   ");
        rc_seg_add(&t, &used, cap, BOLD, a->rc_code);
        rc_seg_add(&t, &used, cap, CYAN, "   \xe2\x94\x82");
        (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
        free(t.buf);
        add_fit(tail, CYAN,
                "    \xe2\x94\x94\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x98",
                a->cols);
        (void)tui_lines_add(tail, "", 0);
        add_fit(tail, "", "  Approve only if your phone shows the same 6 digits.", a->cols);
        (void)tui_lines_add(tail, "", 0);
        t = (app_text){NULL, 0, 0};
        used = 0;
        rc_seg_add(&t, &used, cap, BOLD, "  y");
        rc_seg_add(&t, &used, cap, DIM, " approve \xc2\xb7 ");
        rc_seg_add(&t, &used, cap, BOLD, "n");
        rc_seg_add(&t, &used, cap, DIM, " decline \xc2\xb7 ");
        rc_seg_add(&t, &used, cap, BOLD, "esc");
        rc_seg_add(&t, &used, cap, DIM, " cancel");
        (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
        free(t.buf);
        return;
    }
    if (!a->rc_url[0]) {
        add_fit(tail, DIM, "  Making the pairing offer\xe2\x80\xa6", a->cols);
        return;
    }
    const char *qr_rows[64];
    size_t qr_lens[64];
    int qr_n = 0, qr_w = 0;
    for (const char *at = a->ov_data ? a->ov_data : ""; *at && qr_n < 64;) {
        const char *nl = strchr(at, '\n');
        size_t n = nl ? (size_t)(nl - at) : strlen(at);
        if (n > 0) {
            qr_rows[qr_n] = at;
            qr_lens[qr_n] = n;
            if (qr_n == 0) {
                qr_w = (int)tui_width(at, n);
            }
            qr_n++;
        }
        at += n + (nl != NULL);
    }
    char host[256];
    rc_url_host(a->rc_url, host, sizeof host);
    int has_code = a->rc_pair_code[0] != '\0';
    int rpanel_n = has_code ? 11 : 5;
    int left_pad = a->cols >= 76 ? 2 : 1;
    int link_rows = has_code ? 0 : (int)((strlen(a->rc_url) + cap - 1) / cap);
    int overhead = 1 + 1 + (a->ov_hint[0] ? 1 : 0) + (a->rc_note[0] ? 1 : 0) + 2 + (a->up_ready ? 1 : 0);
    int side_by_side = qr_n > 0 && a->cols >= 74 && left_pad + qr_w + 3 + 36 <= a->cols;
    int body_rows = side_by_side ? (qr_n > rpanel_n ? qr_n : rpanel_n) + link_rows : qr_n + 1 + rpanel_n + link_rows;
    int show_qr = qr_n > 0 && qr_w <= a->cols && body_rows + overhead <= a->rows;
    int used_rows = show_qr ? body_rows : rpanel_n + link_rows + (qr_n > 0 ? 1 : 0);
    int avail_pad = a->rows - (overhead + used_rows);
    if (avail_pad >= 1) {
        (void)tui_lines_add(tail, "", 0);
    }
    if (side_by_side && show_qr) {
        int rows = qr_n > rpanel_n ? qr_n : rpanel_n;
        int top = qr_n > rpanel_n ? (qr_n - rpanel_n) / 2 : 0;
        for (int i = 0; i < rows; i++) {
            app_text t = {NULL, 0, 0};
            size_t used = 0;
            for (int p = 0; p < left_pad; p++) {
                (void)text_add(&t, " ", 1);
                used++;
            }
            if (i < qr_n) {
                (void)text_add(&t, "\x1b[38;5;231;48;5;16m", 19);
                (void)text_add(&t, qr_rows[i], qr_lens[i]);
                (void)text_add(&t, RESET, strlen(RESET));
                used += (size_t)qr_w;
            } else {
                for (int p = 0; p < qr_w; p++) {
                    (void)text_add(&t, " ", 1);
                    used++;
                }
            }
            if (i >= top && i < top + rpanel_n) {
                rc_seg_add(&t, &used, cap, "", "   ");
                rc_pair_panel_row(a, host, has_code, i - top, &t, &used, cap);
            }
            (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
            free(t.buf);
        }
        if (!has_code) {
            rc_add_link_lines(tail, a->rc_url, a->cols);
        }
    } else {
        if (show_qr) {
            for (int i = 0; i < qr_n; i++) {
                app_text t = {NULL, 0, 0};
                for (int p = 0; p < left_pad && left_pad + qr_w <= a->cols; p++) {
                    (void)text_add(&t, " ", 1);
                }
                (void)text_add(&t, "\x1b[38;5;231;48;5;16m", 19);
                (void)text_add(&t, qr_rows[i], qr_lens[i]);
                (void)text_add(&t, RESET, strlen(RESET));
                (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
                free(t.buf);
            }
            (void)tui_lines_add(tail, "", 0);
        } else if (qr_n > 0) {
            add_fit(tail, DIM, "  Make the window taller to show the QR code", a->cols);
        }
        for (int i = 0; i < rpanel_n; i++) {
            app_text t = {NULL, 0, 0};
            size_t used = 0;
            rc_seg_add(&t, &used, cap, "", left_pad >= 2 ? "  " : " ");
            rc_pair_panel_row(a, host, has_code, i, &t, &used, cap);
            (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
            free(t.buf);
        }
        if (!has_code) {
            rc_add_link_lines(tail, a->rc_url, a->cols);
        }
    }
    if (avail_pad >= 2) {
        (void)tui_lines_add(tail, "", 0);
    }
    {
        app_text t = {NULL, 0, 0};
        size_t used = 0;
        rc_seg_add(&t, &used, cap, "", left_pad >= 2 ? "  " : " ");
        if (has_code) {
            rc_seg_add(&t, &used, cap, "", "c");
            rc_seg_add(&t, &used, cap, DIM, " copy code \xc2\xb7 ");
            rc_seg_add(&t, &used, cap, "", "l");
            rc_seg_add(&t, &used, cap, DIM, " copy link \xc2\xb7 ");
            rc_seg_add(&t, &used, cap, "", "esc");
            rc_seg_add(&t, &used, cap, DIM, " cancel");
        } else {
            rc_seg_add(&t, &used, cap, "", "c");
            rc_seg_add(&t, &used, cap, DIM, " copy link \xc2\xb7 ");
            rc_seg_add(&t, &used, cap, "", "esc");
            rc_seg_add(&t, &used, cap, DIM, " cancel");
        }
        (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
        free(t.buf);
    }
    if (a->ov_hint[0]) {
        app_text t = {NULL, 0, 0};
        size_t used = 0;
        rc_seg_add(&t, &used, cap, GREEN, left_pad >= 2 ? "  \xe2\x9c\x93 " : " \xe2\x9c\x93 ");
        rc_seg_add(&t, &used, cap, CYAN, a->ov_hint);
        (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
        free(t.buf);
    }
    if (a->rc_note[0]) {
        add_fit(tail, strncmp(a->rc_note, "\xe2\x9c\x97", 3) == 0 ? RED : "", a->rc_note, a->cols);
    }
}

static void overlay_lines(app *a, tui_lines *tail) {
    char line[1024];
    int first = a->ov_sel < 10 ? 0 : a->ov_sel - 9;
    if (a->ov == OV_REMOTE) { /* its first line says whether it is on and copied: it wraps rather than lose its end */
        tui_lines w = {NULL, 0, 0};
        (void)tui_wrap(a->ov_title, strlen(a->ov_title), a->cols > 2 ? (size_t)a->cols : 2, &w);
        for (size_t i = 0; i < w.n; i++) {
            add_fit(tail, BOLD, w.lines[i], a->cols);
        }
        tui_lines_clear(&w);
    } else {
        add_fit(tail, BOLD, a->ov_title, a->cols);
    }
    if (a->ov == OV_REMOTE && a->rc_pairing) {
        rc_pair_lines(a, tail);
        return;
    }
    if (a->ov == OV_REMOTE) { /* a page, not a list: the QR code white on black on any theme */
        /* Its rows, wrapped as they will be: a QR code that does not fit with
         * the rest (and the footer) is left out, never cut. */
        int need = 4, qr = 0, noted = 0;
        for (const char *at = a->ov_data ? a->ov_data : ""; *at;) {
            const char *nl = strchr(at, '\n');
            size_t n = nl ? (size_t)(nl - at) : strlen(at);
            int w = (int)tui_width(at, n);
            need += *at == TUI_REMOTE_QR ? 1 : a->cols > 0 && w > a->cols ? (w + a->cols - 1) / a->cols : 1;
            qr |= *at == TUI_REMOTE_QR;
            at += n + (nl != NULL);
        }
        qr = qr && need <= a->rows;
        for (char *at = a->ov_data ? a->ov_data : ""; *at;) {
            char *nl = strchr(at, '\n');
            size_t n = nl ? (size_t)(nl - at) : strlen(at);
            char *one = strndup(at, n);
            if (one) {
                if (one[0] == TUI_REMOTE_QR && qr) {
                    add_fit(tail, "\x1b[38;5;231;48;5;16m", one + 1, a->cols);
                } else if (one[0] == TUI_REMOTE_QR) {
                    if (!noted) {
                        add_fit(tail, DIM, "Make the window taller to show the QR code", a->cols);
                        noted = 1;
                    }
                } else if (one[0] == RC_LINK) { /* whole rows of it, wrapped by the terminal: its selection takes it as one line */
                    size_t cols = a->cols > 2 ? (size_t)a->cols : 2, left = n - 1;
                    for (const char *l = one + 1; left > 0;) {
                        size_t take = tui_fit(l, left, cols);
                        app_text t = {NULL, 0, 0};
                        take = take ? take : left;
                        (void)text_add(&t, l, take);
                        (void)text_add(&t, RESET, strlen(RESET));
                        if (take < left) {
                            (void)text_add(&t, TUI_ROW_WRAPS, strlen(TUI_ROW_WRAPS));
                        }
                        (void)tui_lines_add(tail, t.buf, t.len);
                        free(t.buf);
                        l += take;
                        left -= take;
                    }
                } else { /* the command wraps rather than lose its end */
                    tui_lines w = {NULL, 0, 0};
                    const char *style = strncmp(one, "\xe2\x9c\x97", 3) == 0 ? RED : one[0] == RC_DIM ? DIM : "";
                    if (one[0] == RC_DIM) {
                        memmove(one, one + 1, strlen(one));
                    }
                    (void)tui_wrap(one, strlen(one), a->cols > 2 ? (size_t)a->cols : 2, &w);
                    for (size_t i = 0; i < w.n; i++) {
                        add_fit(tail, style, w.lines[i], a->cols);
                    }
                    if (w.n == 0) {
                        add_fit(tail, "", "", a->cols);
                    }
                    tui_lines_clear(&w);
                }
                free(one);
            }
            at += n + (nl != NULL);
        }
        if (a->ov_hint[0]) {
            add_fit(tail, CYAN, a->ov_hint, a->cols);
        }
        return;
    }
    if (ov_filterable(a)) {
        (void)snprintf(line, sizeof line, "> %s", a->ov_filter);
        add_fit(tail, "", line, a->cols);
    }
    for (int r = 0; r < 10 && first + r < (int)a->ov_m; r++) {
        int i = (int)a->ov_order[first + r], sel = first + r == a->ov_sel;
        const char *mark = a->ov == OV_SCOPED ? (a->ov_on[i] ? "[x] " : "[ ] ")
                           : (a->ov == OV_THINKING || a->ov == OV_TRUST) ? (a->ov_on[i] ? "\xe2\x9c\x93 " : "  ")
                                                                         : "";
        (void)snprintf(line, sizeof line, "%s %s%s", sel ? "\xe2\x86\x92" : " ", mark, a->ov_label[i]);
        add_fit(tail, sel ? CYAN : "", line, a->cols);
        if (a->ov == OV_FORK) {
            (void)snprintf(line, sizeof line, "  Message %d of %d", i + 1, a->ov_n);
            add_fit(tail, DIM, line, a->cols);
        }
    }
    if (a->ov_m == 0 && !(a->ov == OV_ASK && !a->ov_n)) {
        add_fit(tail, DIM, a->ov_n ? "  nothing matches" : "  nothing to show", a->cols);
    } else if (a->ov_m > 10) {
        (void)snprintf(line, sizeof line, "  (%d/%zu)", a->ov_sel + 1, a->ov_m);
        add_fit(tail, DIM, line, a->cols);
    }
    {
        tui_lines h = {NULL, 0, 0}; /* a long hint wraps rather than lose its end */
        (void)tui_wrap(a->ov_hint, strlen(a->ov_hint), a->cols > 2 ? (size_t)a->cols : 2, &h);
        for (size_t i = 0; i < h.n; i++) {
            add_fit(tail, DIM, h.lines[i], a->cols);
        }
        tui_lines_clear(&h);
    }
}

/* A key on /rc out of a pairing. The two lines take c, q, p, d and s (and r for an older pic remote); any other key there closes the page
 * and is returned (1), to be typed in the conversation. The phones' page takes p, R and the numbers; the QR code's, nothing. */
static int rc_page_key(app *a, char c) {
    if (a->rc_ssh) {
        if (c == 'c' || c == 'C') {
            rc_copy(a);
            rc_render(a);
        }
        return 0;
    }
    if (a->rc_confirm) {
        rc_key(a, c);
        return 0;
    }
    if (a->rc_devices == 0 && a->rc_view != RC_DEVICES) {
        if (c == 'p') {
            rc_key(a, c);
            return 0;
        }
        ov_free(a);
        return 1;
    }
    if (a->rc_view == RC_DEVICES) {
        if (c == 'p') {
            a->rc_view = RC_MAIN;
            a->rc_direct = 0;
        }
        if (c == 'p' || c == 'R' || c == 'u' || (c >= '1' && c <= '8')) {
            rc_key(a, c);
        }
        return 0;
    }
    if (a->rc_view == RC_QR) {
        if (a->rc_direct) {
            ov_free(a);
            return 1;
        }
        a->rc_view = RC_MAIN;
        rc_render(a);
        return 0;
    }
    switch (c) {
    case 'c':
    case 'C':
        rc_copy(a);
        rc_render(a);
        break;
    case 'q':
    case 'd':
        a->rc_view = c == 'q' ? RC_QR : RC_DEVICES;
        a->rc_direct = 0;
        a->rc_note[0] = '\0';
        rc_render(a);
        break;
    case 'p':
    case 's':
        rc_key(a, c);
        break;
    case 'r':
        if (a->rc_on && a->rc_stale) {
            rc_key(a, c);
            break;
        }
        ov_free(a);
        return 1;
    default:
        ov_free(a);
        return 1;
    }
    return 0;
}

static void overlay_key(app *a, const tui_key *k) {
    size_t len = strlen(a->ov_filter);
    int moved = k->kind == TUI_KEY_UP || k->kind == TUI_KEY_DOWN || k->kind == TUI_KEY_PAGEUP || k->kind == TUI_KEY_PAGEDOWN;
    switch (k->kind) {
    case TUI_KEY_UP:
        a->ov_sel = a->ov_m ? (a->ov_sel + (int)a->ov_m - 1) % (int)a->ov_m : 0;
        break;
    case TUI_KEY_DOWN:
        a->ov_sel = a->ov_m ? (a->ov_sel + 1) % (int)a->ov_m : 0;
        break;
    case TUI_KEY_PAGEUP:
        a->ov_sel = a->ov_sel > 10 ? a->ov_sel - 10 : 0;
        break;
    case TUI_KEY_PAGEDOWN:
        a->ov_sel = a->ov_m ? (a->ov_sel + 10 < (int)a->ov_m ? a->ov_sel + 10 : (int)a->ov_m - 1) : 0;
        break;
    case TUI_KEY_ENTER:
        ov_enter(a);
        break;
    case TUI_KEY_CTRL_S:
        if (a->ov == OV_SCOPED) {
            scoped_save(a);
        }
        break;
    case TUI_KEY_CTRL_O:
        if (a->ov == OV_TREE) {
            static const char *const modes[] = {"default", "no-tools", "user-only", "labeled-only", "all"};
            size_t idx = 0;
            while (idx < 5 && strcmp(modes[idx], a->tree_filter) != 0) {
                idx++;
            }
            (void)snprintf(a->tree_filter, sizeof a->tree_filter, "%s", modes[(idx + 1) % 5]);
            ov_free(a);
            tree_open(a, NULL, 1);
        }
        break;
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C:
        if (a->ov == OV_THEME) { /* the earlier theme comes back (and the settings panel, when it opened this) */
            theme_use(a, a->theme_prev);
            ov_free(a);
            break;
        }
        if (a->ov == OV_SUMMARY) { /* Pi: back to the tree */
            ov_free(a);
            tree_open(a, a->branch_at, 1);
            break;
        }
        if (a->ov == OV_REMOTE && a->rc_pairing) { /* the pairing stops; the page stays */
            rc_cancel(a);
            break;
        }
        if (a->ov == OV_REMOTE && a->rc_confirm) {
            a->rc_confirm = 0;
            rc_render(a);
            break;
        }
        if (a->ov == OV_REMOTE && !a->rc_ssh && a->rc_view != RC_MAIN && !a->rc_direct) { /* back to /rc's two lines */
            a->rc_view = RC_MAIN;
            a->rc_note[0] = '\0';
            rc_render(a);
            break;
        }
        ov_free(a);
        break;
    case TUI_KEY_BACKSPACE:
    case TUI_KEY_KILL_START:
    case TUI_KEY_DELETE_WORD:
        if (ov_filterable(a)) {
            (void)tui_filter_edit(a->ov_filter, sizeof a->ov_filter, k); /* the keys every filter shares */
            ov_refilter(a);
        }
        break;
    case TUI_KEY_HOME:
    case TUI_KEY_CTRL_HOME:
        a->ov_sel = 0;
        break;
    case TUI_KEY_END:
    case TUI_KEY_CTRL_END:
        a->ov_sel = a->ov_m ? (int)a->ov_m - 1 : 0;
        break;
    case TUI_KEY_CHAR:
        if (a->ov == OV_REMOTE) {
            if (a->rc_pairing) {
                rc_pair_key(a, k->text[0]);
            } else if (!tui_editor_empty(a->ed) && !a->rc_confirm) { /* a draft is being typed: the page's letters are text */
                tui_key typed = *k;
                ov_free(a);
                on_key(a, &typed);
            } else if (rc_page_key(a, k->text[0])) { /* the page closed on a key it does not take: the editor gets it */
                tui_key typed = *k;
                on_key(a, &typed);
            }
        } else if (a->ov == OV_WAKES) {
            wk_key(a, k->text[0]);
        } else if (a->ov == OV_ASK && strcmp(a->ask_kind, "confirm") == 0) { /* y / n */
            char ask[24];
            (void)snprintf(ask, sizeof ask, "%s", a->ov_data ? a->ov_data : "0");
            if (k->text[0] == 'y' || k->text[0] == 'Y' || k->text[0] == 'n' || k->text[0] == 'N') {
                ov_free(a);
                ask_answer(a, ask, k->text[0] == 'y' || k->text[0] == 'Y' ? "true" : "false");
            }
        } else if (a->ov == OV_APPROVE) { /* y / n */
            char name[16];
            (void)snprintf(name, sizeof name, "%s", a->ov_data ? a->ov_data : "");
            if (k->text[0] == 'y' || k->text[0] == 'Y' || k->text[0] == 'n' || k->text[0] == 'N') {
                ov_free(a);
                wk_decide(a, name, k->text[0] == 'y' || k->text[0] == 'Y');
            }
        } else if (a->ov == OV_SHARE) { /* y / N */
            if (k->text[0] == 'y' || k->text[0] == 'Y') {
                share_run(a);
            } else if (k->text[0] == 'n' || k->text[0] == 'N') {
                ov_free(a);
                notice(a, DIM, "not shared");
            }
        } else if (a->ov == OV_SCOPED && k->text[0] == ' ' && a->ov_m) {
            a->ov_on[a->ov_order[a->ov_sel]] = (unsigned char)!a->ov_on[a->ov_order[a->ov_sel]];
        } else if (ov_filterable(a) && len + strlen(k->text) < sizeof a->ov_filter) {
            memcpy(a->ov_filter + len, k->text, strlen(k->text) + 1);
            ov_refilter(a);
        }
        break;
    default:
        break;
    }
    if (moved) {
        theme_preview(a);
    }
}

/* Ctrl+P: the next model. With a scope (/scoped-models) that is the next
 * one of it, in its patterns' order (a wildcard's matches alphabetically);
 * otherwise the next model with a key, in the picker's order (Pi cycles its
 * available models when no scope is set). */
static void cycle_model(app *a, int dir) {
    patterns pl = {NULL, 0};
    int *list = NULL, n = 0, at = -1;
    load_models_in(a, 0, 0); /* one stable order: ranked, the current model would always come first (Pi's _cycleAvailableModel) */
    (void)cl_scoped_each(add_pattern, &pl);
    list = malloc(((size_t)a->nmodels + 1) * sizeof *list);
    for (int i = 0; list && pl.n == 0 && i < a->nmodels; i++) {
        list[n++] = i;
    }
    for (size_t j = 0; list && j < pl.n; j++) {
        int from = n;
        for (int i = 0; i < a->nmodels; i++) {
            int seen = 0;
            for (int k = 0; k < n; k++) {
                seen |= list[k] == i;
            }
            if (!seen && scope_matches(pl.p[j], a->mp_models[i])) {
                int p = n++;
                while (p > from && strcmp(a->mp_models[list[p - 1]], a->mp_models[i]) > 0) {
                    list[p] = list[p - 1];
                    p--;
                }
                list[p] = i;
            }
        }
    }
    for (int k = 0; k < n; k++) {
        at = strcmp(a->mp_models[list[k]], a->model) == 0 ? k : at;
    }
    if (n < 2) {
        notice(a, DIM, pl.n ? "only one model in the scope (/scoped-models changes it)" : "only one model available");
    } else {
        use_model(a, list[at < 0 ? (dir < 0 ? n - 1 : 0) : (at + (dir < 0 ? n - 1 : 1)) % n], dir < 0 ? USE_CYCLE_BACK : USE_CYCLE);
    }
    free(list);
    patterns_free(&pl);
}

/* ---- slash commands ------------------------------------------------------ */

static const struct {
    const char *name, *hint, *what;
} commands[] = {
    {"settings", "", "open the settings, even while a reply runs"},
    {"config", "", "open the settings (Claude Code's name for /settings)"},
    {"model", "[provider/model]", "select a model"},
    {"scoped-models", "", "choose the models Ctrl+P cycles"},
    {"thinking", "[level]", "set the thinking level"},
    {"tree", "", "navigate the conversation tree (switch branches)"},
    {"new", "", "start a new conversation"},
    {"resume", "[ID]", "resume another conversation"},
    {"delete", "[ID|NAME]", "delete this conversation, or another (/restore brings it back)"},
    {"restore", "[ID|NAME]", "bring back the conversation deleted last, or that one"},
    {"trash", "", "list deleted conversations; enter restores one"},
    {"archived", "", "list archived conversations; enter resumes one, a unarchives it"},
    {"name", "NAME", "name this conversation"},
    {"session", "", "show this conversation's info and stats"},
    {"fork", "[ENTRY]", "pick an earlier message to branch from (or give an ENTRY, see /log)"},
    {"rewind", "", "go back to an earlier message: restore the conversation, the files, or both"},
    {"clone", "", "duplicate this conversation at its current point"},
    {"compact", "[FOCUS]", "summarize the history now"},
    {"copy", "", "copy the last reply"},
    {"export", "[FILE.html | DIR]", "write this conversation as a web page (or Pi session files into DIR)"},
    {"import", "FILE", "import a Pi session file as a conversation"},
    {"share", "", "share this conversation as a secret gist or an artifact"},
    {"loop", "[EVERY] PROMPT", "send PROMPT now and every 5m, 1h, ... (10m when not given); alone: the list"},
    {"monitor", "[--done] COMMAND", "each new line of COMMAND's output wakes this conversation (--done: once, when it exits)"},
    {"goal", "CONDITION [--check CMD]", "work in rounds until CONDITION is true (CMD exits 0, or the model says so); pause, resume, clear"},
    {"stop", "", "pause every loop, monitor and goal of this conversation, and list them"},
    {"remote-control", "[pair|devices|qr|off|ssh]", "open this conversation on your phone: its link, copied, or pairing (also /rc)"},
    {"reload", "", "reload project instructions, skills, prompt templates, the model catalog, keybindings and themes"},
    {"trust", "[yes|no]", "save the workspace trust decision"},
    {"changelog", "", "show what changed"},
    {"restart", "", "start the newer pic that was installed, on this conversation"},
    {"bug", "TEXT", "record a bug report (kept locally, sent nowhere)"},
    {"auth", "", "every key and sign-in: what is left, which the model uses; enter fixes the selected one"},
    {"login", "[PROVIDER]", "sign in or store an API key for PROVIDER; without one, choose the provider (/auth's a)"},
    {"logout", "[PROVIDER]", "remove PROVIDER's stored sign-in or API key; without one, /auth"},
    {"key", "", "the same as /auth"},
    {"mcp", "[add ARGS | login NAME | logout NAME]",
     "the MCP servers, their state, sign-in and tools; add takes pic mcp add's arguments"},
    {"agents", "[inspect|steer|stop|allow|deny ID ...]", "watch, steer, stop and approve subagents"},
    {"portal", "[SLUG|HARNESS]", "zoom into a subagent or open a live interactive ACP harness portal"},
    {"back", "", "exit Portal Mode and return to the parent conversation"},
    {"to", "SLUG [--interrupt] MSG", "send a direct message to a live subagent (queues by default)"},
    {"codemode", "[on|off]", "switch the codemode tool (scripts that call the other tools) for this session"},
    {"permissions", "[MODE]", "which tool calls ask you first: allow, ask-edits, ask-all or read-only, for this conversation"},
    {"mouse", "[on|off]", "capture the mouse in fullscreen or leave it to the terminal, for this session (alt+m)"},
    {"hotkeys", "", "show keyboard shortcuts"},
    {"help", "[TOPIC]", "keys and commands, or a topic of the manual (pic help)"},
    {"quit", "", "quit pic"},
};
#define NCOMMANDS (sizeof commands / sizeof commands[0])
#define MENU_ROWS 5 /* rows shown at once (Pi's autocompleteMaxVisible) */
#define MENU_MAX 128 /* items kept, scrolled through */

static int is_builtin(const char *name, size_t len) {
    if ((len == 4 && strncmp(name, "exit", 4) == 0) || (len == 2 && strncmp(name, "rc", 2) == 0)) {
        return 1;
    }
    for (size_t i = 0; i < NCOMMANDS; i++) {
        if (strlen(commands[i].name) == len && strncmp(commands[i].name, name, len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The template LINE ("/name ARGS") calls, unless a built-in command has the name. */
static const tui_command *template_for(const app *a, const char *line) {
    size_t len;
    if (line[0] != '/') {
        return NULL;
    }
    len = strcspn(line + 1, " \t\r\n");
    if (!len || is_builtin(line + 1, len)) {
        return NULL;
    }
    for (size_t i = 0; i < a->tpl.n; i++) {
        if (strlen(a->tpl.v[i].name) == len && strncmp(a->tpl.v[i].name, line + 1, len) == 0) {
            return &a->tpl.v[i];
        }
    }
    return NULL;
}

/* Whether LINE ("/skill:name ARGS") names a skill when skill slash commands are enabled. */
static int skill_for(const app *a, const char *line) {
    size_t len;
    if (!a->skill_commands || strncmp(line, "/skill:", 7) != 0) {
        return 0;
    }
    len = strcspn(line + 7, " \t\r\n");
    for (size_t i = 0; i < a->skl.n; i++) {
        if (strlen(a->skl.v[i].name) == len && strncmp(a->skl.v[i].name, line + 7, len) == 0) {
            return 1;
        }
    }
    return 0;
}

static void commands_free(tui_commands *c) {
    for (size_t i = 0; i < c->n; i++) {
        free(c->v[i].name);
        free(c->v[i].description);
        free(c->v[i].hint);
    }
    free(c->v);
    c->v = NULL;
    c->n = 0;
}

static void commands_add(tui_commands *c, const char *name, const char *description, const char *hint) {
    tui_command *v = realloc(c->v, (c->n + 1) * sizeof *v);
    if (!v) {
        return;
    }
    c->v = v;
    v[c->n].name = strdup(name);
    v[c->n].description = strdup(description ? description : "");
    v[c->n].hint = strdup(hint ? hint : "");
    c->n++;
}

/* (Re)reads the templates and skills (get_commands): the user's, and the
 * workspace's when it is trusted. */
static void load_templates(app *a) {
    pic_model m;
    char err[PIC_ERR_CAP], members[64], *data, *warning;
    long window = a->o->context_window >= 0 ? a->o->context_window
                  : pic_model_resolve(a->model, &m, err, sizeof err) == 0 ? m.context_window : a->window;
    commands_free(&a->skl);
    commands_free(&a->tpl);
    (void)snprintf(members, sizeof members, "\"contextWindow\":%ld", window);
    if (!(data = cl_ask("get_commands", members, NULL, 0))) {
        notice(a, RED, "could not read the skills and prompt templates");
        return;
    }
    for (int i = 0;; i++) {
        char key[64], *name, *source, *description, *hint;
        (void)snprintf(key, sizeof key, "$.commands[%d].name", i);
        if (!(name = cl_get(data, key))) {
            break;
        }
        (void)snprintf(key, sizeof key, "$.commands[%d].source", i);
        source = cl_get(data, key);
        (void)snprintf(key, sizeof key, "$.commands[%d].description", i);
        description = cl_get(data, key);
        (void)snprintf(key, sizeof key, "$.commands[%d].argumentHint", i);
        hint = cl_get(data, key);
        if (source && strcmp(source, "skill") == 0) {
            commands_add(&a->skl, strncmp(name, "skill:", 6) == 0 ? name + 6 : name, description, NULL);
        } else {
            commands_add(&a->tpl, name, description, hint);
        }
        free(name);
        free(source);
        free(description);
        free(hint);
    }
    if ((warning = cl_get(data, "$.skillsWarning"))) { /* queued: at startup the width is not known yet; warn_flush shows it */
        char *line = malloc(strlen(warning) + 8);
        if (line) {
            (void)snprintf(line, strlen(warning) + 8, "pic: %s\n", warning);
            warn_add(a, line);
            free(line);
        }
        free(warning);
    }
    free(data);
}

/* @file completion's listing: pic's list_files, which leaves out what the ignore files say. */
static size_t at_list(void *ctx, const char *base, atfile_found **out) {
    char members[4600], *dir = cl_member("dir", base), *data;
    sqlite3_stmt *q = NULL;
    size_t n = 0, cap = 0;
    (void)ctx;
    *out = NULL;
    (void)snprintf(members, sizeof members, "%s,\"maxEntries\":%d,\"maxDepth\":%d", dir ? dir : "\"dir\":\".\"",
                   ATFILE_MAX_ENTRIES, ATFILE_MAX_DEPTH);
    free(dir);
    if (!(data = cl_ask("list_files", members, NULL, 0))) {
        return 0;
    }
    if (sqlite3_prepare_v2(cl_db,
                           "SELECT json_extract(value, '$[0]'), json_extract(value, '$[1]'), json_extract(value, '$[2]')"
                           " FROM json_each(?1, '$.entries')",
                           -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW && sqlite3_column_text(q, 0)) {
            if (n == cap) {
                atfile_found *v = realloc(*out, (cap ? cap * 2 : 256) * sizeof *v);
                if (!v) {
                    break;
                }
                *out = v;
                cap = cap ? cap * 2 : 256;
            }
            (*out)[n].path = strdup((const char *)sqlite3_column_text(q, 0));
            (*out)[n].is_dir = sqlite3_column_int(q, 1);
            (*out)[n].depth = sqlite3_column_int(q, 2);
            if ((*out)[n].path) {
                n++;
            }
        }
    }
    sqlite3_finalize(q);
    free(data);
    return n;
}

/* The @file menu (Pi: files and folders under the workspace for "@" + a
 * partial path). Fills labels/values; the list is kept while the token is
 * unchanged so a redraw does not walk the tree again. */
static size_t at_items_for(app *a, char labels[][256], char values[][256], size_t cap) {
    const char *t = tui_editor_text(a->ed);
    char query[512], key[520];
    size_t start, n;
    int quoted;
    if (!atfile_token(t, tui_editor_cursor(a->ed), &start, query, sizeof query, &quoted)) {
        a->at_valid = 0;
        return 0;
    }
    (void)snprintf(key, sizeof key, "%d%s", quoted, query);
    if (!a->at_valid || strcmp(key, a->at_key) != 0) {
        a->at_n = atfile_candidates(a->o->workspace, query, quoted, a->at_items, sizeof a->at_items / sizeof *a->at_items,
                                    at_list, NULL);
        (void)snprintf(a->at_key, sizeof a->at_key, "%s", key);
        a->at_valid = 1;
    }
    n = a->at_n < cap ? a->at_n : cap;
    for (size_t i = 0; i < n; i++) {
        (void)snprintf(labels[i], 256, "%s", a->at_items[i].label);
        (void)snprintf(values[i], 256, "%s", a->at_items[i].value);
    }
    return n;
}

/* Puts the chosen completion in place of the token; a folder keeps the
 * cursor inside it so the next level completes, a file adds a space (Pi's
 * applyCompletion). */
static void at_accept(app *a, size_t sel) {
    const char *t = tui_editor_text(a->ed);
    char query[512], v[ATFILE_VALUE_MAX + 2];
    size_t start, cur = tui_editor_cursor(a->ed), len, end = cur;
    int quoted;
    const atfile_item *it = &a->at_items[sel];
    if (!atfile_token(t, cur, &start, query, sizeof query, &quoted)) {
        return;
    }
    len = strlen(it->value);
    if (it->value[len - 1] == '"' && t[end] == '"') {
        end++; /* the closing quote is already there */
    }
    (void)snprintf(v, sizeof v, "%s%s", it->value, it->is_dir ? "" : " ");
    tui_editor_replace(a->ed, start, end, v, it->is_dir && it->value[len - 1] == '"' ? len - 1 : strlen(v));
    a->at_valid = 0;
    a->menu_sel = 0;
}

static size_t pt_csv_split(const char *csv, char *copy, size_t copy_cap, const char **items, size_t max_items) {
    size_t count = 0;
    char *p;
    if (!csv || !*csv || !copy || !copy_cap || !items || !max_items) {
        return 0;
    }
    (void)snprintf(copy, copy_cap, "%s", csv);
    p = copy;
    while (*p && count < max_items) {
        char *comma = strchr(p, ',');
        char *end;
        if (comma) {
            *comma = '\0';
        }
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        end = p + strlen(p);
        while (end > p && (end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        if (*p) {
            int dup = 0;
            for (size_t i = 0; i < count; i++) {
                if (strcmp(items[i], p) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                items[count++] = p;
            }
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return count;
}

static size_t pt_csv_menu(const char *csv, const char *prefix, const char *q, char labels[][256], char values[][256],
                          size_t cap) {
    char copy[1024];
    const char *items[64];
    size_t ord[64], count, n;
    if (cap == 0) {
        return 0;
    }
    count = pt_csv_split(csv, copy, sizeof copy, items, sizeof items / sizeof items[0]);
    if (count == 0) {
        return 0;
    }
    n = tui_fuzzy_filter(q, items, count, ord);
    for (size_t i = 0; i < n && i < cap; i++) {
        (void)snprintf(labels[i], 256, "%.255s", items[ord[i]]);
        (void)snprintf(values[i], 256, "%s %.235s", prefix, items[ord[i]]);
    }
    return n < cap ? n : cap;
}

/* The menu for what is typed: commands while the first word is typed after
 * "/", model names after "/model ". Fills labels (display) and values (what
 * is inserted); returns how many, and whether they are commands. */
static size_t menu_items(app *a, char labels[][256], char values[][256], size_t cap, int *is_command) {
    const char *t = tui_editor_text(a->ed), *s = t;
    size_t cur = tui_editor_cursor(a->ed), n = 0;
    while (*s == ' ') {
        s++;
    }
    *is_command = 0;
    if (strcmp(t, a->menu_dismissed) != 0 && (n = at_items_for(a, labels, values, cap)) > 0) {
        *is_command = 2;
        return n;
    }
    if (*s != '/' || memchr(t, '\n', cur) || cur < (size_t)(s - t) + 1 || strcmp(t, a->menu_dismissed) == 0) {
        return 0;
    }
    if (!strpbrk(s, " \t")) {
        if (a->pt.on) {
            static const struct {
                const char *name, *hint, *what;
            } pt_commands[] = {
                {"help", "", "show Portal Mode commands and keys"},
                {"model", "[NAME]", "open model picker or switch the harness model"},
                {"thinking", "[LEVEL]", "show or switch thinking effort"},
                {"permissions", "[MODE]", "show or switch permission mode (allow, ask-user, ask-edits, read-only)"},
                {"interrupt", "MSG", "cancel current turn and send MSG immediately (alt+enter)"},
                {"cancel", "", "cancel the running turn (esc)"},
                {"stop", "", "cancel the running turn (alias for /cancel)"},
                {"agents", "[...]", "open the subagents panel"},
                {"portal", "[TARGET]", "switch to another subagent or ACP harness"},
                {"back", "", "exit Portal Mode and return to parent conversation (ctrl+b)"},
                {"auth", "", "open the Auth panel (keys, sign-ins, endpoints)"},
                {"settings", "", "open the Settings panel"},
                {"copy", "", "copy the last reply"},
                {"hotkeys", "", "show keyboard shortcuts"},
                {"quit", "", "quit pic"},
            };
            enum { NPTCMDS = sizeof pt_commands / sizeof pt_commands[0] };
            const char *names[NPTCMDS];
            size_t ord[NPTCMDS];
            char query[128];
            size_t shown = 0;
            (void)snprintf(query, sizeof query, "%s", s + 1);
            for (size_t i = 0; i < NPTCMDS; i++) {
                names[i] = pt_commands[i].name;
            }
            n = tui_fuzzy_filter(query, names, NPTCMDS, ord);
            for (size_t i = 0; i < n && shown < cap; i++) {
                const char *name = pt_commands[ord[i]].name;
                const char *hint = pt_commands[ord[i]].hint;
                const char *what = pt_commands[ord[i]].what;
                (void)snprintf(labels[shown], 256, "/%-13s %s%s%s", name, hint, *hint && *what ? " \xe2\x80\x94 " : "", what);
                (void)snprintf(values[shown], 256, "/%s", name);
                shown++;
            }
            *is_command = 1;
            return shown;
        }
        size_t skl_n = a->skill_commands ? a->skl.n : 0;
        size_t total = NCOMMANDS + a->tpl.n + skl_n;
        const char **names = malloc(total * sizeof *names);
        size_t *ord = malloc(total * sizeof *ord);
        char (*skill_names)[80] = malloc((skl_n + 1) * sizeof *skill_names);
        char query[128];
        size_t shown = 0;
        if (!names || !ord || !skill_names) {
            free(names);
            free(ord);
            free(skill_names);
            return 0;
        }
        (void)snprintf(query, sizeof query, "%s", s + 1);
        for (size_t i = 0; i < NCOMMANDS; i++) {
            names[i] = commands[i].name;
        }
        for (size_t i = 0; i < a->tpl.n; i++) { /* a built-in of the same name hides the template */
            names[NCOMMANDS + i] = is_builtin(a->tpl.v[i].name, strlen(a->tpl.v[i].name)) ? "" : a->tpl.v[i].name;
        }
        for (size_t i = 0; i < skl_n; i++) {
            (void)snprintf(skill_names[i], sizeof skill_names[i], "skill:%s", a->skl.v[i].name);
            names[NCOMMANDS + a->tpl.n + i] = skill_names[i];
        }
        n = tui_fuzzy_filter(query, names, total, ord);
        for (size_t i = 0; i < n && shown < cap; i++) {
            const char *name, *hint, *what;
            if (ord[i] < NCOMMANDS) {
                name = commands[ord[i]].name, hint = commands[ord[i]].hint, what = commands[ord[i]].what;
            } else if (ord[i] >= NCOMMANDS + a->tpl.n) {
                name = names[ord[i]], hint = "", what = a->skl.v[ord[i] - NCOMMANDS - a->tpl.n].description;
            } else if (*names[ord[i]]) {
                const tui_command *tp = &a->tpl.v[ord[i] - NCOMMANDS];
                name = tp->name, hint = tp->hint, what = tp->description;
            } else {
                continue;
            }
            (void)snprintf(labels[shown], 256, "/%-13s %s%s%s", name, hint, *hint && *what ? " \xe2\x80\x94 " : "", what);
            (void)snprintf(values[shown], 256, "/%s", name);
            shown++;
        }
        free(names);
        free(ord);
        free(skill_names);
        *is_command = 1;
        return shown;
    }
    if (a->pt.on) {
        if (strncmp(s, "/model ", 7) == 0) {
            const char *q = s + 7;
            while (*q == ' ') {
                q++;
            }
            return pt_csv_menu(a->pt.available_models, "/model", q, labels, values, cap);
        }
        if (strncmp(s, "/thinking ", 10) == 0) {
            const char *q = s + 10;
            while (*q == ' ') {
                q++;
            }
            return pt_csv_menu(a->pt.available_efforts, "/thinking", q, labels, values, cap);
        }
        if (strncmp(s, "/permissions ", 13) == 0) {
            const char *q = s + 13;
            while (*q == ' ') {
                q++;
            }
            return pt_csv_menu("allow, ask-user, ask-edits, read-only", "/permissions", q, labels, values, cap);
        }
        return 0;
    }
    if (strncmp(s, "/model ", 7) == 0 && !a->mp_open) { /* the open picker's rows are the models' arrays */
        const char *q = s + 7;
        size_t *ord;
        while (*q == ' ') {
            q++;
        }
        if (!a->nmodels || a->mp_all) {
            load_models(a);
        }
        ord = malloc(((size_t)a->nmodels + 1) * sizeof *ord);
        if (!ord) {
            return 0;
        }
        {
            const char **texts = malloc(((size_t)a->nmodels + 1) * sizeof *texts);
            if (texts) {
                for (int i = 0; i < a->nmodels; i++) {
                    texts[i] = a->mp_models[i];
                }
                n = tui_fuzzy_filter(q, texts, (size_t)a->nmodels, ord);
                free(texts);
            }
        }
        for (size_t i = 0; i < n && i < cap; i++) {
            const char *m = a->mp_models[ord[i]], *slash = strchr(m, '/');
            (void)snprintf(labels[i], 256, "%s  [%.*s]", slash ? slash + 1 : m, slash ? (int)(slash - m) : 0, m);
            (void)snprintf(values[i], 256, "/model %s", m);
        }
        free(ord);
        return n < cap ? n : cap;
    }
    return 0;
}

static void menu_lines(app *a, tui_lines *tail) {
    char labels[MENU_MAX][256], values[MENU_MAX][256];
    int is_command;
    size_t n = menu_items(a, labels, values, MENU_MAX, &is_command);
    if (a->menu_sel >= (int)n) {
        a->menu_sel = 0;
    }
    /* Pi's SelectList: a window of MENU_ROWS centred on the selection, and
     * "  (selected/total)" under it when the list is longer. */
    size_t from = 0, to = n;
    if (n > MENU_ROWS) {
        long f = (long)a->menu_sel - MENU_ROWS / 2;
        from = f < 0 ? 0 : (size_t)f > n - MENU_ROWS ? n - MENU_ROWS : (size_t)f;
        to = from + MENU_ROWS;
    }
    for (size_t i = from; i < to; i++) {
        add_fit(tail, (int)i == a->menu_sel ? CYAN : DIM, labels[i], a->cols);
    }
    if (n > MENU_ROWS) {
        char info[48];
        (void)snprintf(info, sizeof info, "  (%d/%zu)", a->menu_sel + 1, n);
        add_fit(tail, DIM, info, a->cols);
    }
}

/* Keys the menu takes while it shows: up/down choose, tab completes, enter
 * completes and (for a command) runs it, esc hides it. 1 when taken. */
static int menu_key(app *a, const tui_key *k) {
    char labels[MENU_MAX][256], values[MENU_MAX][256];
    int is_command;
    size_t n;
    if (k->kind != TUI_KEY_UP && k->kind != TUI_KEY_DOWN && k->kind != TUI_KEY_TAB && k->kind != TUI_KEY_ENTER &&
        k->kind != TUI_KEY_ESC) {
        return 0;
    }
    n = menu_items(a, labels, values, MENU_MAX, &is_command);
    if (n == 0) {
        return 0;
    }
    if (a->menu_sel >= (int)n) {
        a->menu_sel = 0;
    }
    if (is_command == 2 && (k->kind == TUI_KEY_TAB || k->kind == TUI_KEY_ENTER)) {
        at_accept(a, (size_t)a->menu_sel);
        return 1;
    }
    switch (k->kind) {
    case TUI_KEY_UP:
        a->menu_sel = (a->menu_sel + (int)n - 1) % (int)n;
        return 1;
    case TUI_KEY_DOWN:
        a->menu_sel = (a->menu_sel + 1) % (int)n;
        return 1;
    case TUI_KEY_ESC:
        (void)snprintf(a->menu_dismissed, sizeof a->menu_dismissed, "%s", tui_editor_text(a->ed));
        return 1;
    case TUI_KEY_TAB: {
        char v[260];
        (void)snprintf(v, sizeof v, "%s ", values[a->menu_sel]);
        tui_editor_set(a->ed, is_command ? v : values[a->menu_sel]);
        a->menu_sel = 0;
        return 1;
    }
    default: /* ENTER */
        if (is_command && template_for(a, values[a->menu_sel]) && *template_for(a, values[a->menu_sel])->hint) {
            char v[260]; /* a template that takes arguments: complete it, the next Enter sends */
            (void)snprintf(v, sizeof v, "%s ", values[a->menu_sel]);
            tui_editor_set(a->ed, v);
            a->menu_sel = 0;
        } else if (is_command) {
            char *v = strdup(values[a->menu_sel]);
            tui_editor_clear(a->ed);
            a->menu_sel = 0;
            if (v) {
                if (a->pt.on) {
                    portal_submit(a, v, 0, NULL, 0);
                } else {
                    submit(a, v);
                }
            }
            free(v);
        } else if (strncmp(values[a->menu_sel], "/model ", 7) == 0 ||
                   (a->pt.on && (strncmp(values[a->menu_sel], "/thinking ", 10) == 0 ||
                                 strncmp(values[a->menu_sel], "/permissions ", 13) == 0))) {
            /* one Enter: the only model offered, or one chosen with the arrows; else what is typed, which
             * switches on one clear match and otherwise opens the picker on the matches */
            const char *typed = tui_editor_text(a->ed);
            char *v;
            typed += strspn(typed, " ");
            v = strdup((a->pt.on || n == 1 || a->menu_sel > 0) ? values[a->menu_sel] : typed);
            tui_editor_clear(a->ed);
            a->menu_sel = 0;
            if (v) {
                if (a->pt.on) {
                    portal_submit(a, v, 0, NULL, 0);
                } else {
                    submit(a, v);
                }
            }
            free(v);
        } else {
            tui_editor_set(a->ed, values[a->menu_sel]);
            /* the argument is in place; the next Enter runs it, as in Pi */
            (void)snprintf(a->menu_dismissed, sizeof a->menu_dismissed, "%s", tui_editor_text(a->ed));
            a->menu_sel = 0;
        }
        return 1;
    }
}

static int over_ssh(void);

/* Copies TEXT and says where it went. Here, the system's own clipboard command (clipboard.h),
 * which is the one way a terminal that ignores OSC 52 (Terminal.app) gets it. Over ssh that
 * command would fill the far machine's clipboard, so the terminal is asked instead with OSC 52
 * (through tmux's passthrough inside it; not for very long text), as it is here when there is no
 * such command. What the terminal did with OSC 52 cannot be known: COPY_TERMINAL is "asked". */
static int copy_text(const char *t) {
    size_t n = strlen(t), len;
    char *osc;
    if (!over_ssh() && tui_clipboard_write(t, n) == 0) {
        return COPY_NATIVE;
    }
    osc = tui_term_osc52(t, n, getenv("TMUX") != NULL, &len);
    if (osc) {
        ssize_t w = write(STDOUT_FILENO, osc, len);
        free(osc);
        return w == (ssize_t)len ? COPY_TERMINAL : COPY_NONE;
    }
    return COPY_NONE;
}

static void flash_for(app *a, const char *msg, long ms) {
    (void)snprintf(a->flash, sizeof a->flash, "%s", msg);
    a->flash_until = now_ms() + ms;
}

static void flash(app *a, const char *msg) {
    flash_for(a, msg, 1500);
}

/* Fullscreen: the transcript selection to the clipboard (Pi's
 * copySelectionToClipboard), with its "Copied!" flash. 0 when nothing is selected. */
static int copy_selection(app *a) {
    char *t = tui_render_selection(a->r);
    if (!t) {
        return 0;
    }
    (void)copy_text(t);
    free(t);
    flash(a, "Copied!");
    return 1;
}

static void copy_last(app *a) {
    if (a->last_reply && *a->last_reply) {
        if (copy_text(a->last_reply) != COPY_NONE) {
            notice(a, DIM, "Copied last agent message to clipboard");
        } else {
            notice(a, RED, "Could not copy: this text is too long for the terminal's clipboard");
        }
    } else {
        notice(a, RED, "Error: No agent messages to copy yet.");
    }
}

/* What /hotkeys adds to the bindings of keybindings.json: input that is not an action. */
static const char hotkeys_extra[] =
    "\nOther:\n"
    "  Esc Esc on an empty editor  open /rewind (the setting doubleEscapeAction: tree, fork or none)\n"
    "  !cmd   run a bash command, recorded in the conversation (the model sees it with your next message)\n"
    "  !!cmd  run a bash command, output stays out of the context       Esc  cancel it\n"
    "  Fullscreen: the wheel scrolls the transcript, dragging selects (copied at once, or with the copy key when\n"
    "  fullscreenCopyOnSelect is false); Ctrl+F searches it (Pi's Ctrl+Shift+F too), elsewhere Ctrl+F is cursor right\n"
    "  A click opens a link; a right click hands the mouse to the terminal (its menu, selection, " LINK_CLICK ") until a key\n"
    "  Enter while a reply runs: steer it (Claude Code); Up on the first line pulls queued messages back; Esc Esc clears a draft\n"
    "  \\ then Enter: a newline (Claude Code)    Ctrl+L redraws the screen (Claude Code); the model picker is /model, Alt+P\n"
    "  Ctrl+D on an empty editor: press twice within 800 ms to exit (Claude Code)\n"
    "  Ctrl+R: search prompt history; type to filter, Ctrl+R again for an older match, Enter takes it into the editor, Esc cancels\n"
    "  Fullscreen search: the keys listed under Fullscreen; while the box is open typing goes to the query\n"
    "Defaults that differ from Pi are in the README (Mac Terminal and iTerm2 send these without Option as Meta).\n"
    "Rebind any action in ~/.pic/keybindings.json (Pi's format); /reload applies it.";

/* ---- /login: a provider, a method, then the sign-in or the key, in place --------
 * As Pi's (oauth-selector.ts and its login dialog): the picker shows what each
 * provider uses now; a provider with a subscription sign-in asks which method;
 * the key and the store's passphrase are typed into masked fields (paste
 * works); a sign-in runs as `pic auth login PROVIDER --pipe` in a child, whose
 * JSON lines give the address to open, and Esc or Ctrl-C cancels it. Nothing
 * is printed outside the interface, and nothing ends pic. */

/* PROVIDER's settings into m: 0, or -1 with the notice shown. */
static int login_provider(app *a, const char *provider, pic_model *m) {
    char name[128], err[256];
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if (pic_model_keyname(provider, m)) {
        return 0;
    }
    if (pic_model_resolve(name, m, err, sizeof err) != 0 || strcmp(m->provider, provider) != 0) {
        notice(a, RED, "unknown provider %s (/login PROVIDER; pic models --all lists them)", provider);
        return -1;
    }
    return 0;
}

/* What PROVIDER uses now, as a request would find it. */
static void login_state(const char *provider, char *out, size_t cap) {
    pic_model m;
    char err[256], name[128];
    const char *label = pic_cred_oauth_label(provider);
    (void)snprintf(name, sizeof name, "%s/x", provider);
    if (!pic_model_keyname(provider, &m) && pic_model_resolve(name, &m, err, sizeof err) != 0) {
        (void)snprintf(out, cap, "\xe2\x80\xa2 unknown");
        return;
    }
    switch (pic_cred_source_of(provider, m.key_env, m.key_literal)) {
    case PIC_CRED_STORED_OAUTH:
    case PIC_CRED_STORED_KEY: {
        /* A stored credential is used first; say so when it shadows the variable. */
        const char *v = m.key_env[0] ? getenv(m.key_env) : NULL;
        char also[128] = "";
        if (v && *v) {
            (void)snprintf(also, sizeof also, " (in use; %s also set)", m.key_env);
        }
        if (pic_cred_source_of(provider, m.key_env, m.key_literal) == PIC_CRED_STORED_OAUTH) {
            (void)snprintf(out, cap, "\xe2\x9c\x93 signed in (%s)%s", label ? label : "subscription", also);
        } else {
            (void)snprintf(out, cap, "\xe2\x9c\x93 API key (stored)%s", also);
        }
        break;
    }
    case PIC_CRED_ENV:
        (void)snprintf(out, cap, "\xe2\x9c\x93 env: %s", m.key_env);
        break;
    case PIC_CRED_LITERAL:
        (void)snprintf(out, cap, "\xe2\x9c\x93 models.json");
        break;
    default:
        (void)snprintf(out, cap, m.key_env[0] ? "\xe2\x80\xa2 not configured" : "\xe2\x80\xa2 no key needed");
    }
}

static int login_pick_row(void *ctx, const char *provider) {
    app *a = ctx;
    char row[256], state[160];
    login_state(provider, state, sizeof state);
    (void)snprintf(row, sizeof row, "%-14s %s%s", provider, state,
                   pic_cred_oauth_label(provider) ? "  [subscription or API key]" : "");
    ov_add(a, row, provider, 0);
    return 0;
}

/* The provider picker, the model's provider selected. */
static void login_picker(app *a) {
    char current[64];
    (void)snprintf(current, sizeof current, "%.*s", (int)strcspn(a->model, "/"), a->model);
    ov_open(a, OV_LOGIN_PROVIDER, "Log in  (type to filter \xc2\xb7 up/down \xc2\xb7 enter: choose \xc2\xb7 esc)",
            "Choose a provider; each shows what it uses now.");
    (void)cl_each("get_providers", "$.providers", login_pick_row, a);
    ov_refilter(a);
    for (size_t i = 0; i < a->ov_m; i++) {
        if (strcmp(a->ov_id[a->ov_order[i]], current) == 0) {
            a->ov_sel = (int)i;
        }
    }
}

/* ---- keys: /key and alt+k, the footer's key, and the swap prompt ---------------
 * A provider may hold several keys (cred.h); pic remembers what the last
 * reply said of each. /key lists them all with that state, and Enter makes
 * one the provider's active key. When a reply is refused for its key, the
 * child leaves the request unfinished and says so (key_failure); the prompt
 * then offers another key, another model, a wait or a new login, with the
 * cost of starting the cache again. pic never swaps keys on its own. */

static long long key_wall_ms(void) { return (long long)(pic_platform_get()->wall_ns() / 1000000); }

/* The provider MODEL resolves to (a bare claude- id is anthropic's), into
 * out, and its settings into m: 0, or -1. */
static int key_model_provider(const char *model, char *out, size_t cap, pic_model *m) {
    char err[256];
    if (pic_model_resolve(model, m, err, sizeof err) != 0) {
        out[0] = '\0';
        return -1;
    }
    (void)snprintf(out, cap, "%s", m->provider);
    return 0;
}

/* A choice of key for PROVIDER made here replaces --key's for it, in this
 * process and in the requests it starts. */
static void key_run_replace(app *a, const char *provider, const char *label) {
    if (a->key_run[0] && strcmp(a->key_run_provider, provider) == 0) {
        (void)snprintf(a->key_run, sizeof a->key_run, "%s", label);
        (void)pic_cred_override(provider, label); /* --key already holds its slot */
    }
}

/* PROVIDER's settings into m: 0, or -1. */
static int key_provider_model(const char *provider, pic_model *m) {
    char name[128], err[256];
    (void)snprintf(name, sizeof name, "%s/x", provider);
    return pic_model_resolve(name, m, err, sizeof err) == 0 && strcmp(m->provider, provider) == 0 ? 0 : -1;
}

typedef struct {
    int n, env_active;
    char label[PIC_CRED_LABEL_CAP], alert[96], other_alert[96];
    long long now;
} key_scan;

/* NAME's recorded or reported expiry in words ("expires in 6 days (29 Nov, recorded)", "expired 22 Nov
 * (recorded)") into out, "" with none: 2 expired, 1 within keyExpiryWarnDays, 0 otherwise. */
static int key_expiry_words(const char *name, long long now, char *out, size_t cap) {
    long long exp = 0, left;
    char src[16], day[16], *w = cl_setting("keyExpiryWarnDays");
    long warn = w && *w ? strtol(w, NULL, 10) : 7;
    time_t t;
    struct tm tm;
    free(w);
    out[0] = '\0';
    if (!pic_cred_expiry_of(name, &exp, src, sizeof src, NULL)) {
        return 0;
    }
    left = exp - now;
    t = (time_t)(exp / 1000);
    (void)strftime(day, sizeof day, "%d %b", gmtime_r(&t, &tm));
    if (left <= 0) {
        (void)snprintf(out, cap, "expired %s (%s)", day, src);
        return 2;
    }
    (void)snprintf(out, cap, "expires in %lld day%s (%s, %s)", (left + 86399999LL) / 86400000LL, left <= 86400000LL ? "" : "s", day,
                   src);
    return left <= (long long)warn * 86400000LL;
}

static int key_scan_entry(void *ctx, const pic_cred_entry *e) {
    key_scan *k = ctx;
    pic_key_health h;
    char al[96];
    k->n++;
    (void)pic_cred_health_of(e->name, &h);
    pic_cred_key_alert(&h, k->now, al, sizeof al);
    if (!al[0] && e->active) { /* a key in use that expires soon, or has */
        char when[96];
        if (key_expiry_words(e->name, k->now, when, sizeof when)) {
            (void)snprintf(al, sizeof al, "! %.80s", when);
        }
    }
    if (e->active) {
        (void)snprintf(k->label, sizeof k->label, "%s", e->label);
        k->env_active = strcmp(e->kind, "env") == 0;
        (void)snprintf(k->alert, sizeof k->alert, "%s", al);
    } else if (al[0] && !k->other_alert[0]) {
        (void)snprintf(k->other_alert, sizeof k->other_alert, "%s: %s", al, e->label);
    }
    return 0;
}

/* The footer's key and warning for the model's provider, read at most every
 * two seconds (or at once after a change: key_seg_at 0). The key is shown
 * only when the provider has more than one or uses its variable. */
static void key_footer(app *a) {
    key_scan k;
    pic_model m;
    char provider[PIC_CRED_PROVIDER_CAP];
    if (a->key_seg_at && now_ms() - a->key_seg_at < 2000) {
        return;
    }
    a->key_seg_at = now_ms();
    a->key_seg[0] = a->key_alert[0] = '\0';
    pic_cred_model(a->model); /* the model's key follows its rule */
    if (key_model_provider(a->model, provider, sizeof provider, &m) != 0) {
        return;
    }
    memset(&k, 0, sizeof k);
    k.now = key_wall_ms();
    (void)pic_cred_entries(provider, m.key_env, m.key_literal, key_scan_entry, &k);
    if (k.label[0] && (k.n > 1 || k.env_active)) {
        (void)snprintf(a->key_seg, sizeof a->key_seg, "%s", k.label);
    }
    (void)snprintf(a->key_alert, sizeof a->key_alert, "%s", k.alert[0] ? k.alert : k.other_alert);
}


/* ---- free checks of keys, in a child ----------------------------------------
 * `pic auth status --refresh` runs in a child of its own (it holds no terminal and never asks for
 * the passphrase), so a slow provider cannot stall the interface; it records what it learns in the
 * credential table, which the footer and /key read. Opening /key checks every key not checked in
 * ten minutes; starting up checks the active one, and gives up on it after two seconds. */
static int keychk_setting_offline(const app *a) {
    char *offline;
    int on;
    if (a && a->o->offline) {
        return 1;
    }
    offline = cl_setting("offline");
    on = offline && strcmp(offline, "true") == 0;
    free(offline);
    return on;
}

static int keychk_start(app *a, const char *const *args, long limit_ms) {
    const char *off = getenv("PIC_NO_KEY_CHECKS"); /* a test seam */
    if ((off && *off) || keychk_setting_offline(a)) { /* no check goes out on its own */
        return 0;
    }
    if (a->keychk_on) {
        a->keychk_more = args[3] == NULL; /* only an all-keys check waits its turn */
        return 0;
    }
    if (spawn(a, &a->keychk, args) != 0) {
        return -1;
    }
    a->keychk_on = 1;
    a->keychk_at = now_ms();
    a->keychk_limit_ms = limit_ms;
    return 0;
}

/* FNV-1a of TEXT, never 0 (0: none). */
static unsigned long long text_hash(const char *text) {
    unsigned long long h = 1469598103934665603ULL;
    for (; *text; text++) {
        h = (h ^ (unsigned char)*text) * 1099511628211ULL;
    }
    return h ? h : 1;
}

/* Keys just saved: each one's free check goes out in turn (after the running one, if any), and
 * when it answers a refusal is said in words with the way to forget the key. */
static void saved_next(app *a) {
    char id[PIC_CRED_PROVIDER_CAP + PIC_CRED_LABEL_CAP + 2];
    const char *args[] = {"auth", "status", "--check", id, NULL};
    if (a->sv_run || a->nsv == 0 || a->keychk_on) {
        return;
    }
    (void)snprintf(id, sizeof id, "%s:%s", a->sv[0].provider, a->sv[0].label);
    (void)keychk_start(a, args, 12000);
    a->sv_run = a->keychk_on;
    if (!a->sv_run) { /* checks are off: none of them goes out */
        a->nsv = 0;
    }
}

static void saved_check(app *a, const char *provider, const char *label) {
    if (a->nsv < (int)(sizeof a->sv / sizeof a->sv[0])) {
        (void)snprintf(a->sv[a->nsv].provider, sizeof a->sv[0].provider, "%s", provider);
        (void)snprintf(a->sv[a->nsv].label, sizeof a->sv[0].label, "%s", label && *label ? label : "default");
        a->nsv++;
    }
    saved_next(a);
}

static void saved_report(app *a) {
    char words[400], row[PIC_CRED_PROVIDER_CAP + PIC_CRED_LABEL_CAP + 2];
    int v = pic_cred_verdict(a->sv[0].provider, a->sv[0].label, words, sizeof words);
    (void)snprintf(row, sizeof row, strcmp(a->sv[0].label, "default") == 0 ? "%s" : "%s:%s", a->sv[0].provider, a->sv[0].label);
    if (v == 1) {
        notice(a, RED, "pic: %s It is saved all the same; /logout %s forgets it.", words, row);
    } else if (v == 2) {
        notice(a, DIM, "%s It is saved.", words);
    }
    a->sv_run = 0;
    a->nsv--;
    memmove(a->sv, a->sv + 1, (size_t)a->nsv * sizeof a->sv[0]);
}

/* The active key of the model's provider, once, as the interface starts. */
static void keychk_startup(app *a) {
    char provider[PIC_CRED_PROVIDER_CAP];
    pic_model m;
    const char *args[] = {"auth", "status", "--refresh", "--active", provider, NULL};
    if (key_model_provider(a->model, provider, sizeof provider, &m) == 0) {
        (void)keychk_start(a, args, 2000);
    }
}

/* The check running: its rows fill in as answers arrive; when it ends the footer rereads. */
static void pump_keychk(app *a) {
    int status;
    (void)drain(&a->keychk);
    if (a->au.on) {
        au_build(a);
    }
    if (waitpid(a->keychk.pid, &status, WNOHANG) != a->keychk.pid) {
        if (now_ms() - a->keychk_at > a->keychk_limit_ms) {
            (void)kill(a->keychk.pid, SIGTERM);
            a->keychk_limit_ms = 1 << 30; /* once */
        }
        return;
    }
    (void)drain(&a->keychk);
    if (a->keychk.out >= 0) {
        close(a->keychk.out);
    }
    if (a->keychk.err >= 0) {
        close(a->keychk.err);
    }
    free(a->keychk.outbuf.buf);
    free(a->keychk.errbuf.buf);
    memset(&a->keychk, 0, sizeof a->keychk);
    a->keychk.out = a->keychk.err = -1;
    a->keychk_on = 0;
    a->key_seg_at = 0;
    if (a->au.on) {
        au_build(a);
    }
    if (a->sv_run) {
        saved_report(a);
    }
    saved_next(a);
    if (a->keychk_more && !a->keychk_on) {
        const char *args[] = {"auth", "status", "--refresh", NULL};
        a->keychk_more = 0;
        (void)keychk_start(a, args, 12000);
    }
}


/* Makes the key ID ("provider label") its provider's active one. */
static void key_chosen(app *a, const char *id) {
    char provider[PIC_CRED_PROVIDER_CAP], err[256];
    const char *label = strchr(id, ' ');
    pic_model m;
    if (!label || (size_t)(label - id) >= sizeof provider) {
        return;
    }
    (void)snprintf(provider, sizeof provider, "%.*s", (int)(label - id), id);
    if (key_provider_model(provider, &m) != 0) {
        return;
    }
    label++;
    if (pic_cred_use(provider, label, m.key_env, m.key_literal, err, sizeof err) != 0) {
        notice(a, RED, "pic: %s", err);
        return;
    }
    key_run_replace(a, provider, label);
    a->key_seg_at = 0;
    notice(a, DIM, "Requests to %s use the key \"%s\" from the next one.", provider, label);
}

/* ---- /auth: every key and sign-in, in the settings panel's frame -----------------------------
 * One row a key or sign-in, grouped by provider (the model's first), with what pic last learnt of
 * it, which models it serves and the row's own keys; a row for the model's provider when it has no
 * key; and one to add a key or sign in. Enter does what the row needs: use a healthy key, replace a
 * refused one, sign in again, add where there is none. Plain keys only: a adds, d removes (after y),
 * c checks, m opens the models. Opening it runs the free checks, and its rows fill in as they answer. */

static void login(app *a, const char *arg);

typedef struct {
    app *a;
    tui_settings *l;
    size_t cap;
    long long now;
    const char *mprov; /* the model's provider */
    const char *ep_data; /* get_endpoints JSON for custom endpoint details */
} au_rows;

static void au_sanitize(const char *src, char *out, size_t cap, size_t max_bytes);

/* Formats " (URL, N models, API)" into OUT when PROVIDER matches a saved endpoint in EP_DATA
 * that does not already have managed valet/cliproxy status rows. Never touches secrets. */
static int au_ep_detail(const char *ep_data, const char *provider, char *out, size_t cap) {
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (!cl_db || !ep_data || !provider || !*provider || !out || !cap) {
        return 0;
    }
    out[0] = '\0';
    if (sqlite3_prepare_v2(
            cl_db,
            "SELECT coalesce(json_extract(value, '$.url'), ''),"
            " coalesce(json_array_length(value, '$.models'), 0),"
            " coalesce(json_extract(value, '$.api'), ''),"
            " coalesce(json_extract(value, '$.mgmtKind'), ''),"
            " coalesce(json_extract(value, '$.status'), '')"
            " FROM json_each(?1, '$.endpoints')"
            " WHERE json_valid(?1) AND json_extract(value, '$.name') = ?2 LIMIT 1",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, ep_data, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, provider, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *mkind = (const char *)sqlite3_column_text(q, 3);
            const char *sjson = (const char *)sqlite3_column_text(q, 4);
            int has_mgmt_rows = mkind && sjson && *sjson &&
                                (strcmp(mkind, "valet") == 0 || strcmp(mkind, "cliproxy") == 0);
            if (!has_mgmt_rows) {
                char url[160] = "", api[48] = "";
                int nmodels = sqlite3_column_int(q, 1);
                au_sanitize((const char *)sqlite3_column_text(q, 0), url, sizeof url, 120);
                au_sanitize((const char *)sqlite3_column_text(q, 2), api, sizeof api, 40);
                if (url[0]) {
                    (void)snprintf(out, cap, " (%s, %d model%s%s%s)", url, nmodels, nmodels == 1 ? "" : "s",
                                   api[0] ? ", " : "", api);
                    found = 1;
                }
            }
        }
    }
    sqlite3_finalize(q);
    return found;
}

static tui_setting *au_row(au_rows *r) {
    tui_setting *row;
    if (r->l->n == r->cap) {
        size_t cap = r->cap ? 2 * r->cap : 16;
        tui_setting *s = realloc(r->l->s, cap * sizeof *s);
        if (!s) {
            return NULL;
        }
        r->l->s = s;
        r->cap = cap;
    }
    row = &r->l->s[r->l->n++];
    memset(row, 0, sizeof *row);
    row->key = strdup("");
    row->kind = strdup("info");
    row->def = strdup("");
    row->def_label = strdup("");
    row->valid = 1;
    return row;
}

static void au_appendf(char *buf, size_t cap, size_t *pos, const char *fmt, ...) {
    va_list ap;
    int n;
    if (!buf || !cap || *pos + 1 >= cap) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = cap - 1 - *pos;
        *pos += (size_t)n < avail ? (size_t)n : avail;
    }
}

static int au_entry(void *ctx, const pic_cred_entry *e) {
    au_rows *r = ctx;
    pic_key_health h;
    tui_setting *row = au_row(r);
    char buf[700], how[64], state[200], active_label[PIC_CRED_LABEL_CAP] = "";
    int bad, own = strcmp(e->provider, r->mprov) == 0 && e->active, stored = strcmp(e->kind, "env") != 0 &&
                                                                              strcmp(e->kind, "file") != 0;
    pic_model m;
    pic_cred_used u;
    if (!row) {
        return 1;
    }
    (void)pic_cred_health_of(e->name, &h);
    bad = pic_cred_key_bad(&h, r->now);
    pic_cred_key_phrase(&h, r->now, state, sizeof state);
    if (strcmp(e->kind, "env") == 0) {
        (void)snprintf(how, sizeof how, "%s", e->env);
    } else if (strcmp(e->kind, "oauth") == 0) {
        (void)snprintf(how, sizeof how, "%s", pic_cred_oauth_label(e->provider) ? pic_cred_oauth_label(e->provider) : "sign-in");
    } else {
        (void)snprintf(how, sizeof how, "%s", strcmp(e->kind, "file") == 0 ? "models.json key" : "API key");
    }
    if (key_provider_model(e->provider, &m) == 0 && pic_cred_active(e->provider, m.key_env, m.key_literal, &u) == 0) {
        (void)snprintf(active_label, sizeof active_label, "%s", u.label);
    }
    (void)snprintf(buf, sizeof buf, "%s %s", e->provider, e->label);
    row->id = strdup(buf);
    row->group = strdup(e->provider);
    (void)snprintf(buf, sizeof buf, "%s%s%s", e->label, e->active ? "*" : "", own ? "  \xe2\x86\x90 this model" : "");
    row->name = strdup(buf);
    {
        char when[96], age[48] = "", win_in[220] = "", win_det[300] = "", cap_in[120] = "", sp_in[80] = "";
        int near = key_expiry_words(e->name, r->now, when, sizeof when);
        long long as_of = h.probed_ms > h.checked_ms ? h.probed_ms : h.checked_ms;
        pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
        int nw = h.has_windows ? pic_cred_windows_decode(h.windows_json, wins, PIC_QUOTA_MAX_WINDOWS) : 0;
        int win_exh = 0, cap_over = 0;
        double bamt = 0.0, bspent = 0.0;
        char bper[16] = "";
        int has_budget = pic_cred_budget_of(e->name, &bamt, bper, sizeof bper);
        const pic_cred_spend *sp = pic_cred_spend_find(r->a->au.spend, r->a->au.nspend, e->name);
        if (strcmp(e->kind, "command") == 0) {
            (void)snprintf(how, sizeof how, "command");
        }
        if (nw > 0) {
            pic_cred_windows_inline(wins, nw, r->now, &win_exh, win_in, sizeof win_in);
            pic_cred_windows_detail(wins, nw, r->now, win_det, sizeof win_det);
            if (wins[0].observed_ms > as_of) {
                as_of = wins[0].observed_ms;
            }
        }
        if (has_budget) {
            double rem, rem_pct;
            char bar[64];
            bspent = sp ? (strcmp(bper, "total") == 0 ? sp->cost_total : sp->cost_month) : 0.0;
            rem = bamt - bspent;
            if (rem <= 0.0) {
                cap_over = 1;
                (void)snprintf(cap_in, sizeof cap_in, "! over $%.2f %s", bamt, strcmp(bper, "total") == 0 ? "cap" : "mo cap");
            } else {
                rem_pct = 100.0 * rem / bamt;
                pic_cred_meter(rem_pct, 6, bar, sizeof bar);
                (void)snprintf(cap_in, sizeof cap_in, "cap %s $%.2f/$%.0f", bar, rem, bamt);
            }
        }
        if (sp) {
            if (sp->cost_30d >= 0.005) {
                (void)snprintf(sp_in, sizeof sp_in, "$%.2f in pic (30d)", sp->cost_30d);
            } else if (sp->turns_7d > 0) {
                (void)snprintf(sp_in, sizeof sp_in, "%lld turn%s (7d)", sp->turns_7d, sp->turns_7d == 1 ? "" : "s");
            }
        }
        if ((h.has_remaining || win_in[0]) && as_of) { /* a number is never shown without its age */
            char a_s[32];
            pic_cred_age_str(as_of, r->now, a_s, sizeof a_s);
            if (a_s[0]) {
                (void)snprintf(age, sizeof age, " \xc2\xb7 %s", a_s);
            }
        }
        /* Direction B inline row: expiry first, then meters/balance/cap, then local spend + age. */
        if (!bad && (win_in[0] || cap_in[0])) {
            size_t pos = 0;
            buf[0] = '\0';
            au_appendf(buf, sizeof buf, &pos, "%s", how);
            if (when[0]) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s%s", near ? "! " : "", when);
            }
            if (h.has_remaining) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s", state);
            }
            if (cap_in[0]) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s", cap_in);
            }
            if (win_in[0]) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s%s", win_exh ? "! " : "", win_in);
            }
            if (!cap_in[0] && !h.has_remaining && sp_in[0]) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s", sp_in);
            }
            if (age[0]) {
                au_appendf(buf, sizeof buf, &pos, "%s", age);
            }
        } else {
            (void)snprintf(buf, sizeof buf, "%s \xc2\xb7 %s%s%s%s%s%s%s%s", how, near ? "! " : "", when,
                           when[0] ? " \xc2\xb7 " : "", bad ? "! " : "", state, sp_in[0] ? " \xc2\xb7 " : "", sp_in, age);
        }
        bad |= near == 2 || cap_over || win_exh;
        row->value = strdup(buf);
        row->valid = !bad;
        if (r->a->au.nrules > 0) { /* the families a rule gives this key */
            size_t pn = strlen(e->provider), used = 0;
            char fams[400] = "";
            for (int i = 0; i < r->a->au.nrules; i++) {
                const pic_cred_rule *k = &r->a->au.rules[i];
                if (strncmp(k->pattern, e->provider, pn) == 0 && k->pattern[pn] == '/' && strcmp(k->label, e->label) == 0 &&
                    used < sizeof fams) {
                    used += (size_t)snprintf(fams + used, sizeof fams - used, "%s%s", used ? ", " : "", k->pattern);
                }
            }
            if (fams[0]) {
                (void)snprintf(buf, sizeof buf, "%s%sFor %s by rule%s", h.reason[0] && bad ? h.reason : "",
                               h.reason[0] && bad ? " " : "", fams, e->active ? ", and the rest of its provider's models." : ".");
                row->description = strdup(buf);
            }
        }
        if (!row->description) {
            if (e->active) {
                char ep_info[260] = "";
                (void)au_ep_detail(r->ep_data, e->provider, ep_info, sizeof ep_info);
                (void)snprintf(buf, sizeof buf, "%s%sFor %s's models%s.", h.reason[0] && bad ? h.reason : "",
                               h.reason[0] && bad ? " " : "", e->provider, ep_info);
            } else {
                (void)snprintf(buf, sizeof buf, "%s%sNot used: %s's requests use \"%s\".", h.reason[0] && bad ? h.reason : "",
                               h.reason[0] && bad ? " " : "", e->provider, active_label[0] ? active_label : "another");
            }
            row->description = strdup(buf);
        }
        /* Selected-row detail drawer: append window reset times, budget progress, and local pic spend. */
        if (row->description && (win_det[0] || has_budget || sp)) {
            char det[900];
            size_t pos = 0;
            det[0] = '\0';
            au_appendf(det, sizeof det, &pos, "%s", row->description);
            if (win_det[0]) {
                au_appendf(det, sizeof det, &pos, "  %s", win_det);
            }
            if (has_budget) {
                au_appendf(det, sizeof det, &pos, "  $%.2f/$%.2f %s cap.", bspent, bamt, bper);
            }
            if (sp && (sp->cost_30d >= 0.005 || sp->turns_7d > 0)) {
                if (sp->cost_30d >= 0.005 && sp->turns_7d > 0) {
                    au_appendf(det, sizeof det, &pos, "  $%.2f in pic (30d), %lld turns (7d).", sp->cost_30d, sp->turns_7d);
                } else if (sp->cost_30d >= 0.005) {
                    au_appendf(det, sizeof det, &pos, "  $%.2f in pic (30d).", sp->cost_30d);
                } else {
                    au_appendf(det, sizeof det, &pos, "  %lld turns in pic (7d).", sp->turns_7d);
                }
            }
            free(row->description);
            row->description = strdup(det);
        }
    }
    if (bad) {
        (void)snprintf(buf, sizeof buf, "%s%s",
                       strcmp(e->kind, "oauth") == 0 ? "enter: sign in again" : stored ? "enter: replace this key"
                                                                                     : "enter: store a key instead",
                       stored ? " \xc2\xb7 e: expiry \xc2\xb7 u: budget \xc2\xb7 d: remove" : " \xc2\xb7 e: expiry \xc2\xb7 u: budget");
    } else {
        (void)snprintf(buf, sizeof buf, "%s \xc2\xb7 b: models for this key \xc2\xb7 e: expiry \xc2\xb7 u: budget%s \xc2\xb7 c: check",
                       e->active ? "in use" : "enter: use this key", stored ? " \xc2\xb7 d: remove" : "");
    }
    row->applies = strdup(buf);
    return 0;
}

static int au_provider(void *ctx, const char *provider) {
    au_rows *r = ctx;
    pic_model m;
    if (strcmp(provider, r->mprov) != 0 && key_provider_model(provider, &m) == 0) {
        (void)pic_cred_entries(provider, m.key_env, m.key_literal, au_entry, ctx);
    }
    return 0;
}

static void au_due_str(long long due_ms, long long now_ms, char *out, size_t cap) {
    long long diff;
    if (!out || !cap) {
        return;
    }
    out[0] = '\0';
    if (due_ms <= 0) {
        return;
    }
    diff = due_ms - now_ms;
    if (diff <= 0) {
        (void)snprintf(out, cap, "! renewal overdue");
    } else if (diff < 3600000LL) {
        long long m = (diff + 59999LL) / 60000LL;
        (void)snprintf(out, cap, "due in %lldm", m < 1 ? 1 : m);
    } else if (diff < 86400000LL) {
        long long mins = (diff + 59999LL) / 60000LL;
        (void)snprintf(out, cap, "due in %lldh %lldm", mins / 60, mins % 60);
    } else {
        (void)snprintf(out, cap, "due in %lldd", (diff + 43200000LL) / 86400000LL);
    }
}

static const char *au_col_str(sqlite3_stmt *q, int col) {
    const char *s = (const char *)sqlite3_column_text(q, col);
    return s ? s : "";
}

/* Defense-in-depth sanitizer: strips ANSI CSI/OSC, C0 (<0x20), DEL (0x7f), and UTF-8 C1 (0xC2 0x80..0x9F). */
static void au_sanitize(const char *src, char *out, size_t cap, size_t max_bytes) {
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    size_t n = 0, limit;
    if (!out || !cap) {
        return;
    }
    limit = cap - 1;
    if (max_bytes > 0 && max_bytes < limit) {
        limit = max_bytes;
    }
    while (*p && n < limit) {
        if ((p[0] == 0x1b && p[1] == '[') || (p[0] == 0xc2 && p[1] == 0x9b)) {
            p += 2;
            while (*p >= 0x20 && *p <= 0x3f) {
                p++;
            }
            if (*p >= 0x40 && *p <= 0x7e) {
                p++;
            }
            continue;
        }
        if ((p[0] == 0x1b && p[1] == ']') || (p[0] == 0xc2 && p[1] == 0x9d)) {
            p += 2;
            while (*p && *p != 0x07) {
                if ((p[0] == 0x1b && p[1] == '\\') || (p[0] == 0xc2 && p[1] == 0x9c)) {
                    p += 2;
                    break;
                }
                p++;
            }
            if (*p == 0x07) {
                p++;
            }
            continue;
        }
        if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) {
            p += 2;
            continue;
        }
        if (p[0] < 0x20 || p[0] == 0x7f) {
            p++;
            continue;
        }
        if (p[0] >= 0x80) {
            size_t clen = (p[0] >= 0xc2 && p[0] <= 0xdf && (p[1] & 0xc0) == 0x80) ? 2
                          : (p[0] >= 0xe0 && p[0] <= 0xef && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) ? 3
                          : (p[0] >= 0xf0 && p[0] <= 0xf4 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
                             (p[3] & 0xc0) == 0x80) ? 4 : 0;
            if (clen == 0) {
                p++;
                continue;
            }
            if (n + clen > limit) {
                break;
            }
            memcpy(out + n, p, clen);
            n += clen;
            p += clen;
            continue;
        }
        out[n++] = (char)*p++;
    }
    out[n] = '\0';
}

static void au_valet_rows(au_rows *r, const char *ename, const char *eurl, const char *sjson, long long status_ms) {
    sqlite3_stmt *q = NULL;
    tui_setting *row;
    int reachable = 1, ledger_valid = 1, lschema = 0, hb_age = 0, needs_attn = 0, idx = 0;
    char maint[40] = "", err_msg[200] = "", age[32] = "", buf[760], det[960];
    if (!cl_db || !sjson || !*sjson) {
        return;
    }
    if (sqlite3_prepare_v2(
            cl_db,
            "SELECT iif(coalesce(json_extract(?1, '$.reachable'), 1), 1, 0),"
            " coalesce(json_extract(?1, '$.error'), ''),"
            " iif(coalesce(json_extract(?1, '$.ledger.valid'), 1), 1, 0),"
            " coalesce(json_extract(?1, '$.ledger.schema'), 0),"
            " coalesce(json_extract(?1, '$.ledger.maintenance'), ''),"
            " coalesce(json_extract(?1, '$.ledger.heartbeat_age_s'), 0),"
            " coalesce(json_extract(?1, '$.ledger.needs_attention'), 0)"
            " WHERE json_valid(?1)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, sjson, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            reachable = sqlite3_column_int(q, 0);
            au_sanitize(au_col_str(q, 1), err_msg, sizeof err_msg, 160);
            ledger_valid = sqlite3_column_int(q, 2);
            lschema = sqlite3_column_int(q, 3);
            au_sanitize(au_col_str(q, 4), maint, sizeof maint, 32);
            hb_age = sqlite3_column_int(q, 5);
            needs_attn = sqlite3_column_int(q, 6);
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (status_ms > 0) {
        pic_cred_age_str(status_ms, r->now, age, sizeof age);
    }
    if ((row = au_row(r)) != NULL) {
        size_t pos = 0, dpos = 0;
        int maint_bad = maint[0] && (strcmp(maint, "stale") == 0 || strcmp(maint, "missing") == 0);
        int bad = !reachable || !ledger_valid || maint_bad || needs_attn > 0;
        (void)snprintf(buf, sizeof buf, "ep:valet:%s", ename);
        row->id = strdup(buf);
        row->group = strdup(ename);
        row->name = strdup("via Valet");
        buf[0] = '\0';
        if (!reachable) {
            au_appendf(buf, sizeof buf, &pos, "! Valet not running");
            if (err_msg[0]) {
                au_appendf(buf, sizeof buf, &pos, " (%s)", err_msg);
            }
        } else {
            au_appendf(buf, sizeof buf, &pos, "%s", ledger_valid ? "valid" : "! ledger invalid");
            if (lschema) {
                au_appendf(buf, sizeof buf, &pos, " s%d", lschema);
            }
            if (maint[0]) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %smaint %s", maint_bad ? "! " : "", maint);
            }
            if (needs_attn > 0) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 ! %d need attention", needs_attn);
            }
        }
        if (age[0]) {
            au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s", age);
        }
        row->value = strdup(buf);
        row->valid = !bad;
        det[0] = '\0';
        au_appendf(det, sizeof det, &dpos, "Valet endpoint %s (%s).", ename, eurl && *eurl ? eurl : "");
        if (!reachable) {
            au_appendf(det, sizeof det, &dpos, " Valet not running%s%s.", err_msg[0] ? ": " : "", err_msg);
        } else {
            au_appendf(det, sizeof det, &dpos, " Ledger %s (schema %d, maintenance %s, heartbeat %ds ago, attention %d).",
                       ledger_valid ? "valid" : "invalid", lschema, maint[0] ? maint : "unknown", hb_age, needs_attn);
        }
        row->description = strdup(det);
        row->applies = strdup("via Valet \xc2\xb7 c: check \xc2\xb7 m: models");
    }
    if (sqlite3_prepare_v2(
            cl_db,
            "SELECT coalesce(json_extract(g.value, '$.alias'), ''),"
            " coalesce(json_extract(g.value, '$.upstream_model'), ''),"
            " coalesce(json_extract(g.value, '$.provider'), ''),"
            " coalesce(json_extract(g.value, '$.kind'), ''),"
            " coalesce((SELECT group_concat(a.value, ', ') FROM json_each(CASE json_type(g.value, '$.apis')"
            "   WHEN 'array' THEN json_extract(g.value, '$.apis') ELSE '[]' END) a WHERE a.type = 'text'), ''),"
            " coalesce(json_extract(g.value, '$.family'), 0),"
            " coalesce(json_extract(g.value, '$.generation'), 0),"
            " coalesce(json_extract(g.value, '$.epochs.connection'), 0),"
            " coalesce(json_extract(g.value, '$.epochs.family'), 0),"
            " coalesce(json_extract(g.value, '$.epochs.grant'), 0),"
            " iif(coalesce(json_extract(g.value, '$.enabled'), 1), 1, 0),"
            " iif(coalesce(json_extract(g.value, '$.retired'), 0), 1, 0),"
            " iif(coalesce(json_extract(g.value, '$.quarantined'), 0), 1, 0),"
            " coalesce(json_extract(g.value, '$.due_ms'), 0),"
            " coalesce(json_extract(g.value, '$.last_outcome'), ''),"
            " coalesce((SELECT group_concat(n.value, ', ') FROM json_each(CASE json_type(g.value, '$.notices')"
            "   WHEN 'array' THEN json_extract(g.value, '$.notices') ELSE '[]' END) n WHERE n.type = 'text'), ''),"
            " coalesce(json_extract(g.value, '$.windows'), '[]')"
            " FROM json_each(?1, '$.grants') g WHERE json_valid(?1) AND g.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, sjson, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char alias[72], upstream[136], prov[56], kind[40], apis[160], outcome[72], notices[200];
            int fam = sqlite3_column_int(q, 5), gen = sqlite3_column_int(q, 6);
            int ep_c = sqlite3_column_int(q, 7), ep_f = sqlite3_column_int(q, 8), ep_g = sqlite3_column_int(q, 9);
            int enabled = sqlite3_column_int(q, 10), retired = sqlite3_column_int(q, 11), quar = sqlite3_column_int(q, 12);
            long long due_ms = sqlite3_column_int64(q, 13);
            const char *wjson = au_col_str(q, 16);
            pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
            int nw = pic_cred_windows_decode(wjson, wins, PIC_QUOTA_MAX_WINDOWS);
            int win_exh = 0, bad_out, due_over = due_ms > 0 && due_ms <= r->now, bad;
            char win_in[220] = "", win_det[300] = "", due[48] = "", full_mod[256];
            size_t pos = 0, dpos = 0;
            if (!(row = au_row(r))) {
                break;
            }
            au_sanitize(au_col_str(q, 0), alias, sizeof alias, 64);
            au_sanitize(au_col_str(q, 1), upstream, sizeof upstream, 128);
            au_sanitize(au_col_str(q, 2), prov, sizeof prov, 48);
            au_sanitize(au_col_str(q, 3), kind, sizeof kind, 32);
            au_sanitize(au_col_str(q, 4), apis, sizeof apis, 150);
            au_sanitize(au_col_str(q, 14), outcome, sizeof outcome, 64);
            au_sanitize(au_col_str(q, 15), notices, sizeof notices, 180);
            bad_out = outcome[0] && strcmp(outcome, "ok") != 0;
            bad = quar || retired || !enabled || notices[0] || bad_out || due_over;
            if (nw > 0) {
                pic_cred_windows_inline(wins, nw, r->now, &win_exh, win_in, sizeof win_in);
                pic_cred_windows_detail(wins, nw, r->now, win_det, sizeof win_det);
                bad |= win_exh;
            }
            if (due_ms > 0) {
                au_due_str(due_ms, r->now, due, sizeof due);
            }
            (void)snprintf(buf, sizeof buf, "ep:grant:%s:%d", ename, idx++);
            row->id = strdup(buf);
            row->group = strdup(ename);
            (void)snprintf(full_mod, sizeof full_mod, "%s/%s", ename, alias);
            (void)snprintf(buf, sizeof buf, "%s%s", alias[0] ? alias : "-",
                           strcmp(r->a->model, full_mod) == 0 ? "  \xe2\x86\x90 this model" : "");
            row->name = strdup(buf);
            buf[0] = '\0';
            if (prov[0]) {
                au_appendf(buf, sizeof buf, &pos, "%s%s%s%s", prov, kind[0] ? " (" : "", kind[0] ? kind : "",
                           kind[0] ? ")" : "");
            }
            if (quar) {
                au_appendf(buf, sizeof buf, &pos, "%s! quarantined", pos ? " \xc2\xb7 " : "");
            }
            if (retired) {
                au_appendf(buf, sizeof buf, &pos, "%s! retired", pos ? " \xc2\xb7 " : "");
            }
            if (!enabled) {
                au_appendf(buf, sizeof buf, &pos, "%s! disabled", pos ? " \xc2\xb7 " : "");
            }
            if (notices[0]) {
                au_appendf(buf, sizeof buf, &pos, "%s! %s", pos ? " \xc2\xb7 " : "", notices);
            }
            if (win_in[0]) {
                au_appendf(buf, sizeof buf, &pos, "%s%s%s", pos ? " \xc2\xb7 " : "", win_exh ? "! " : "", win_in);
            }
            if (due[0]) {
                au_appendf(buf, sizeof buf, &pos, "%s%s", pos ? " \xc2\xb7 " : "", due);
            }
            if (bad_out) {
                au_appendf(buf, sizeof buf, &pos, "%s! last: %s", pos ? " \xc2\xb7 " : "", outcome);
            }
            if (apis[0] && !bad && !win_in[0]) {
                au_appendf(buf, sizeof buf, &pos, "%s%s", pos ? " \xc2\xb7 " : "", apis);
            }
            row->value = strdup(buf[0] ? buf : "ok");
            row->valid = !bad;
            det[0] = '\0';
            if (upstream[0]) {
                au_appendf(det, sizeof det, &dpos, "Upstream %s", upstream);
            } else {
                au_appendf(det, sizeof det, &dpos, "Grant %s", alias);
            }
            if (apis[0]) {
                au_appendf(det, sizeof det, &dpos, " \xc2\xb7 apis: %s", apis);
            }
            au_appendf(det, sizeof det, &dpos, " \xc2\xb7 family %d gen %d epochs %d/%d/%d", fam, gen, ep_c, ep_f, ep_g);
            if (due[0]) {
                au_appendf(det, sizeof det, &dpos, " \xc2\xb7 %s", due);
            }
            if (outcome[0]) {
                au_appendf(det, sizeof det, &dpos, " \xc2\xb7 last: %s", outcome);
            }
            if (notices[0]) {
                au_appendf(det, sizeof det, &dpos, " \xc2\xb7 notices: %s", notices);
            }
            if (win_det[0]) {
                au_appendf(det, sizeof det, &dpos, "  %s", win_det);
            }
            row->description = strdup(det);
            row->applies = strdup("via Valet \xc2\xb7 c: check \xc2\xb7 m: models");
        }
    }
    sqlite3_finalize(q);
}

static void au_cliproxy_rows(au_rows *r, const char *ename, const char *eurl, const char *sjson, long long status_ms) {
    sqlite3_stmt *q = NULL;
    tui_setting *row;
    int reachable = 1, total = 0, active = 0, degraded = 0, idx = 0;
    char err_msg[200] = "", age[32] = "", buf[512], det[640];
    if (!cl_db || !sjson || !*sjson) {
        return;
    }
    if (sqlite3_prepare_v2(
            cl_db,
            "SELECT iif(coalesce(json_extract(?1, '$.reachable'), 1), 1, 0),"
            " coalesce(json_extract(?1, '$.error'), ''),"
            " coalesce((SELECT count(*) FROM json_each(?1, '$.accounts') a WHERE a.type = 'object'), 0),"
            " coalesce((SELECT count(*) FROM json_each(?1, '$.accounts') a WHERE a.type = 'object'"
            "   AND NOT coalesce(json_extract(a.value, '$.disabled'), 0)"
            "   AND NOT coalesce(json_extract(a.value, '$.unavailable'), 0)"
            "   AND coalesce(json_extract(a.value, '$.status'), 'active') IN ('active', 'ok', 'valid', '')), 0)"
            " WHERE json_valid(?1)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, sjson, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            reachable = sqlite3_column_int(q, 0);
            au_sanitize(au_col_str(q, 1), err_msg, sizeof err_msg, 160);
            total = sqlite3_column_int(q, 2);
            active = sqlite3_column_int(q, 3);
            degraded = total - active;
        }
    }
    sqlite3_finalize(q);
    q = NULL;
    if (status_ms > 0) {
        pic_cred_age_str(status_ms, r->now, age, sizeof age);
    }
    if ((row = au_row(r)) != NULL) {
        size_t pos = 0;
        (void)snprintf(buf, sizeof buf, "ep:cliproxy:%s", ename);
        row->id = strdup(buf);
        row->group = strdup(ename);
        row->name = strdup("CLIProxyAPI");
        buf[0] = '\0';
        if (!reachable) {
            au_appendf(buf, sizeof buf, &pos, "! CLIProxyAPI not running");
            if (err_msg[0]) {
                au_appendf(buf, sizeof buf, &pos, " (%s)", err_msg);
            }
        } else {
            au_appendf(buf, sizeof buf, &pos, "%d active / %d total", active, total);
            if (degraded > 0) {
                au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 ! %d degraded", degraded);
            }
        }
        if (age[0]) {
            au_appendf(buf, sizeof buf, &pos, " \xc2\xb7 %s", age);
        }
        row->value = strdup(buf);
        row->valid = reachable && degraded == 0;
        (void)snprintf(det, sizeof det, "CLIProxyAPI management at %s: %s (%d active, %d degraded of %d).",
                       eurl && *eurl ? eurl : ename, reachable ? "reachable" : "CLIProxyAPI not running", active, degraded,
                       total);
        row->description = strdup(det);
        row->applies = strdup("CLIProxyAPI \xc2\xb7 c: check \xc2\xb7 m: models");
    }
    if (sqlite3_prepare_v2(
            cl_db,
            "SELECT coalesce(json_extract(a.value, '$.label'), json_extract(a.value, '$.provider'), '-'),"
            " coalesce(json_extract(a.value, '$.provider'), 'unknown'),"
            " coalesce(json_extract(a.value, '$.type'), ''),"
            " coalesce(json_extract(a.value, '$.status'), ''),"
            " iif(coalesce(json_extract(a.value, '$.disabled'), 0), 1, 0),"
            " iif(coalesce(json_extract(a.value, '$.unavailable'), 0), 1, 0)"
            " FROM json_each(?1, '$.accounts') a WHERE json_valid(?1) AND a.type = 'object'",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, sjson, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            char lab[64], prov[64], type[64], st[40], st_buf[128];
            int disabled = sqlite3_column_int(q, 4), unavail = sqlite3_column_int(q, 5), bad;
            const char *state_s;
            if (!(row = au_row(r))) {
                break;
            }
            au_sanitize(au_col_str(q, 0), lab, sizeof lab, 48);
            au_sanitize(au_col_str(q, 1), prov, sizeof prov, 48);
            au_sanitize(au_col_str(q, 2), type, sizeof type, 48);
            au_sanitize(au_col_str(q, 3), st, sizeof st, 32);
            if (!prov[0]) {
                (void)snprintf(prov, sizeof prov, "unknown");
            }
            if (!lab[0]) {
                (void)snprintf(lab, sizeof lab, "%s", prov);
            }
            bad = disabled || unavail ||
                  (st[0] && strcmp(st, "active") != 0 && strcmp(st, "ok") != 0 && strcmp(st, "valid") != 0);
            if (disabled && unavail) {
                state_s = "! disabled \xc2\xb7 unavailable";
            } else if (disabled) {
                state_s = "! disabled";
            } else if (unavail) {
                (void)snprintf(st_buf, sizeof st_buf, "! %s \xc2\xb7 unavailable",
                               st[0] && strcmp(st, "active") != 0 ? st : "error");
                state_s = st_buf;
            } else if (bad) {
                (void)snprintf(st_buf, sizeof st_buf, "! %s", st);
                state_s = st_buf;
            } else {
                state_s = "active";
            }
            (void)snprintf(buf, sizeof buf, "ep:acct:%s:%d", ename, idx++);
            row->id = strdup(buf);
            row->group = strdup(ename);
            row->name = strdup(lab);
            if (type[0] && strcmp(type, prov) != 0) {
                (void)snprintf(buf, sizeof buf, "%s (%s) \xc2\xb7 %s", prov, type, state_s);
            } else {
                (void)snprintf(buf, sizeof buf, "%s \xc2\xb7 %s", prov, state_s);
            }
            row->value = strdup(buf);
            row->valid = !bad;
            (void)snprintf(det, sizeof det, "CLIProxyAPI account %s (%s%s%s): status=%s, disabled=%s, unavailable=%s.", lab,
                           prov, type[0] && strcmp(type, prov) != 0 ? "/" : "",
                           type[0] && strcmp(type, prov) != 0 ? type : "", st[0] ? st : "active",
                           disabled ? "yes" : "no", unavail ? "yes" : "no");
            row->description = strdup(det);
            row->applies = strdup("CLIProxyAPI \xc2\xb7 c: check");
        }
    }
    sqlite3_finalize(q);
}

/* Appends saved-endpoint rows from get_endpoints JSON EP_DATA: when ONLY_MPROV is 1, only for
 * MPROV (its Valet/CLIProxyAPI rows); when 0, every other endpoint (key + Valet/CLIProxyAPI).
 * Returns 1 if any Valet/CLIProxyAPI rows were added. */
static int au_endpoints_for(au_rows *r, const char *ep_data, const char *mprov, int only_mprov) {
    sqlite3_stmt *q = NULL;
    int added = 0;
    if (!cl_db || !ep_data ||
        sqlite3_prepare_v2(
            cl_db,
            "SELECT json_extract(value, '$.name'), coalesce(json_extract(value, '$.url'), ''),"
            " iif(coalesce(json_extract(value, '$.hasKey'), 0), 1, 0),"
            " coalesce(json_extract(value, '$.mgmtKind'), ''),"
            " coalesce(json_extract(value, '$.statusAt'), 0),"
            " json_extract(value, '$.status')"
            " FROM json_each(?1, '$.endpoints') WHERE json_valid(?1)",
            -1, &q, NULL) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(q, 1, ep_data, -1, SQLITE_STATIC);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *ename = (const char *)sqlite3_column_text(q, 0);
        const char *eurl = (const char *)sqlite3_column_text(q, 1);
        int has_key = sqlite3_column_int(q, 2);
        const char *mkind = (const char *)sqlite3_column_text(q, 3);
        long long status_ms = sqlite3_column_int64(q, 4);
        const char *sjson = (const char *)sqlite3_column_text(q, 5);
        int is_mprov = ename && mprov && *mprov && strcmp(ename, mprov) == 0;
        if (!ename || (only_mprov ? !is_mprov : is_mprov)) {
            continue;
        }
        if (!only_mprov && has_key) {
            (void)au_provider(r, ename);
        }
        if (mkind && strcmp(mkind, "valet") == 0 && sjson && *sjson) {
            au_valet_rows(r, ename, eurl, sjson, status_ms);
            added = 1;
        } else if (mkind && strcmp(mkind, "cliproxy") == 0 && sjson && *sjson) {
            au_cliproxy_rows(r, ename, eurl, sjson, status_ms);
            added = 1;
        }
    }
    sqlite3_finalize(q);
    return added;
}

static void au_harnesses(au_rows *r) {
    char *hdata = cl_ask("get_harnesses", "", NULL, 0);
    sqlite3_stmt *q = NULL;
    if (!cl_db || !hdata) {
        free(hdata);
        return;
    }
    if (sqlite3_prepare_v2(
            cl_db,
            "SELECT coalesce(json_extract(value, '$.name'), ''),"
            " coalesce(json_extract(value, '$.agentName'), ''),"
            " coalesce(json_extract(value, '$.quotaWindows'), '[]')"
            " FROM json_each(?1, '$.harnesses') WHERE json_valid(?1)",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, hdata, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *hname = (const char *)sqlite3_column_text(q, 0);
            const char *aname = (const char *)sqlite3_column_text(q, 1);
            const char *wjson = (const char *)sqlite3_column_text(q, 2);
            pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
            int nw = (hname && *hname && wjson && wjson[0] == '[')
                         ? pic_cred_windows_decode(wjson, wins, PIC_QUOTA_MAX_WINDOWS)
                         : 0;
            if (nw <= 0) {
                continue;
            }
            tui_setting *row = au_row(r);
            if (!row) {
                break;
            }
            char idbuf[96], namebuf[128], win_in[220] = "", win_det[300] = "", age[48] = "", val[320], det[512];
            int win_exh = 0, is_active_portal = r->a->pt.on && strcmp(r->a->pt.harness, hname) == 0;
            long long as_of = 0;
            for (int i = 0; i < nw; i++) {
                if (wins[i].observed_ms > as_of) {
                    as_of = wins[i].observed_ms;
                }
            }
            pic_cred_windows_inline(wins, nw, r->now, &win_exh, win_in, sizeof win_in);
            pic_cred_windows_detail(wins, nw, r->now, win_det, sizeof win_det);
            if (as_of > 0) {
                char a_s[32];
                pic_cred_age_str(as_of, r->now, a_s, sizeof a_s);
                if (a_s[0]) {
                    (void)snprintf(age, sizeof age, " \xc2\xb7 %s", a_s);
                }
            }
            (void)snprintf(idbuf, sizeof idbuf, "ep:harness:%s", hname);
            (void)snprintf(namebuf, sizeof namebuf, "%s%s", hname, is_active_portal ? "  \xe2\x86\x90 this portal" : "");
            (void)snprintf(val, sizeof val, "%s%s%s", win_exh ? "! " : "", win_in[0] ? win_in : win_det, age);
            (void)snprintf(det, sizeof det, "%s%s%s", (aname && *aname) ? aname : "ACP harness",
                           (aname && *aname && win_det[0]) ? " \xc2\xb7 " : "", win_det);
            row->id = strdup(idbuf);
            row->group = strdup("portals");
            row->name = strdup(namebuf);
            row->value = strdup(val);
            row->valid = !win_exh;
            row->description = strdup(det);
            row->applies = strdup("portal harness quota (observed from live turns)");
        }
    }
    sqlite3_finalize(q);
    free(hdata);
}

/* The rows and the line above them again, from what pic knows now; the selected row stays. */
static void au_build(app *a) {
    au_rows r = {a, &a->au.l, 0, key_wall_ms(), "", NULL};
    char mprov[PIC_CRED_PROVIDER_CAP] = "", key[PIC_CRED_LABEL_CAP] = "", *ep_data;
    pic_model m;
    size_t before;
    tui_setting *row;
    pic_cred_used u;
    int state = pic_cred_state();
    tui_settings_free(&a->au.l);
    free(a->au.rules);
    a->au.nrules = pic_cred_rules(&a->au.rules);
    if (!a->au.spend_at || now_ms() - a->au.spend_at >= 5000) {
        free(a->au.spend);
        a->au.spend = NULL;
        a->au.nspend = pic_cred_spend_all(r.now, &a->au.spend);
        if (a->au.nspend < 0) {
            a->au.nspend = 0;
        }
        a->au.spend_at = now_ms();
    }
    ep_data = cl_ask("get_endpoints", "", NULL, 0);
    r.ep_data = ep_data;
    pic_cred_model(a->model); /* the model's key follows its rule */
    if (key_model_provider(a->model, mprov, sizeof mprov, &m) == 0) {
        int managed = 0;
        r.mprov = mprov;
        before = a->au.l.n;
        (void)pic_cred_entries(mprov, m.key_env, m.key_literal, au_entry, &r);
        managed = au_endpoints_for(&r, ep_data, mprov, 1);
        if (a->au.l.n == before && !managed && (row = au_row(&r)) != NULL) { /* the model's provider has none */
            char buf[300];
            row->id = strdup(mprov);
            row->group = strdup(mprov);
            row->name = strdup("none  \xe2\x86\x90 this model");
            row->value = strdup("no key");
            (void)snprintf(buf, sizeof buf, "The model %s needs a key or a sign-in for %s.", a->model, mprov);
            row->description = strdup(buf);
            row->applies = strdup("enter: add a key or sign in");
        }
        if (pic_cred_active(mprov, m.key_env, m.key_literal, &u) == 0) {
            (void)snprintf(key, sizeof key, "%s", u.label);
        }
    }
    (void)cl_each("get_providers", "$.providers", au_provider, &r);
    /* saved endpoints: their keys and any Valet / CLIProxyAPI management status */
    (void)au_endpoints_for(&r, ep_data, mprov, 0);
    free(ep_data);
    au_harnesses(&r);
    if ((row = au_row(&r)) != NULL) {
        row->id = strdup("+");
        row->group = strdup("");
        row->name = strdup("+ add a key or sign in");
        row->value = strdup("");
        row->description = strdup("Store an API key, sealed, or sign in with a subscription.");
        row->applies = strdup("enter: choose a provider");
    }
    (void)snprintf(a->au.head, sizeof a->au.head, "model %s%s%s \xc2\xb7 store %s", a->model, key[0] ? " \xc2\xb7 key " : "",
                   key, state == PIC_CRED_OPEN ? "open" : state == PIC_CRED_LOCKED ? "not opened yet" : "not made yet");
    a->au.at = now_ms();
}

static void au_close(app *a) {
    a->au.on = 0;
    a->au.confirm[0] = a->au.bind[0] = '\0';
    tui_settings_free(&a->au.l);
    free(a->au.rules);
    a->au.rules = NULL;
    a->au.nrules = 0;
    free(a->au.spend);
    a->au.spend = NULL;
    a->au.nspend = 0;
    a->au.spend_at = 0;
}

/* /auth (and /key, and /logout with no provider): NOTE, when given, under the description. /login
 * with none is /auth's add step, the providers. */
static void au_open(app *a, const char *note) {
    const char *refresh[] = {"auth", "status", "--refresh", NULL};
    char mprov[PIC_CRED_PROVIDER_CAP] = "";
    pic_model m;
    memset(&a->au.p, 0, sizeof a->au.p);
    a->au.p.title = "Auth";
    a->au.p.head = a->au.head;
    a->au.p.hint = "\xe2\x86\x91\xe2\x86\x93 move \xc2\xb7 enter: fix \xc2\xb7 a: add \xc2\xb7 b: models for a key \xc2\xb7 e: expiry \xc2\xb7 "
                   "u: budget \xc2\xb7 d: remove \xc2\xb7 c: check \xc2\xb7 m: models \xc2\xb7 esc: close";
    a->au.confirm[0] = '\0';
    a->au.spend_at = 0;
    a->au.on = 1;
    au_build(a);
    if (a->pt.on && a->pt.harness[0]) {
        char pid[96];
        (void)snprintf(pid, sizeof pid, "ep:harness:%s", a->pt.harness);
        if (tui_settings_get(&a->au.l, pid)) {
            (void)snprintf(a->au.p.sel, sizeof a->au.p.sel, "%s", pid);
        }
    }
    if (!a->au.p.sel[0]) {
        (void)key_model_provider(a->model, mprov, sizeof mprov, &m);
        for (size_t i = 0; i < a->au.l.n; i++) { /* the model's key, or the first refused one */
            if (strcmp(a->au.l.s[i].group, mprov) == 0 && strstr(a->au.l.s[i].name, "this model")) {
                (void)snprintf(a->au.p.sel, sizeof a->au.p.sel, "%s", a->au.l.s[i].id);
            }
        }
    }
    if (note) {
        (void)snprintf(a->au.p.note, sizeof a->au.p.note, "%s", note);
    }
    (void)keychk_start(a, refresh, 12000);
}

static void au_note(app *a, int err, const char *fmt, const char *x, const char *y) {
    (void)snprintf(a->au.p.note, sizeof a->au.p.note, fmt, x, y);
    a->au.p.note_err = err;
}

/* Enter: what the selected row needs. */
static void au_fix(app *a) {
    const tui_setting *row = tui_settings_get(&a->au.l, a->au.p.sel);
    char provider[PIC_CRED_PROVIDER_CAP], id[200];
    const char *label;
    if (!row) {
        return;
    }
    (void)snprintf(id, sizeof id, "%s", row->id);
    if (strcmp(id, "+") == 0) {
        au_close(a);
        login_picker(a);
        return;
    }
    if (strncmp(id, "ep:harness:", 11) == 0) {
        au_note(a, 0, "%s%sPortal harness quota is read-only and updates on each turn.", "", "");
        return;
    }
    if (strncmp(id, "ep:", 3) == 0) {
        au_note(a, 0, "%s%sManaged endpoint status is read-only; press c to refresh.", "", "");
        return;
    }
    label = strchr(id, ' ');
    (void)snprintf(provider, sizeof provider, "%.*s", label ? (int)(label - id) : (int)strlen(id), id);
    if (!label) { /* the model's provider, with no key */
        au_close(a);
        login(a, provider);
        return;
    }
    label++;
    if (!row->valid) {
        int again = strstr(row->applies, "sign in again") != NULL;
        au_close(a); /* row is gone with the list */
        if (again) {
            login_open(a, provider, "Signing in stores the subscription's tokens, sealed, in ~/.pic/pic.sqlite.");
        } else {
            login_begin(a, provider, 0);
            if (strcmp(label, "default") != 0 && strcmp(label, "env") != 0 && strcmp(label, "file") != 0) {
                (void)snprintf(a->lg_label, sizeof a->lg_label, "%s", label); /* stored again under its label */
            }
        }
        return;
    }
    if (strstr(row->name, "*")) {
        au_note(a, 0, "\"%s\" is already the key %s's requests use.", label, provider);
        return;
    }
    key_chosen(a, id);
    au_build(a);
    au_note(a, 0, "%s's requests use \"%s\" from the next one.", provider, label);
}

/* d, then y: removes the selected stored key or sign-in. */
static void au_remove(app *a, int confirmed) {
    const tui_setting *row = tui_settings_get(&a->au.l, a->au.p.sel);
    char provider[PIC_CRED_PROVIDER_CAP], name[PIC_CRED_NAME_CAP];
    const char *label;
    if (row && strncmp(row->id, "ep:", 3) == 0) {
        au_note(a, 0, "%s%sManaged endpoint status is read-only; pic endpoints remove removes the endpoint.", "", "");
        return;
    }
    label = row ? strchr(row->id, ' ') : NULL;
    if (!label) {
        au_note(a, 0, "%s%sChoose a key to remove.", "", "");
        return;
    }
    (void)snprintf(provider, sizeof provider, "%.*s", (int)(label - row->id), row->id);
    label++;
    if (strcmp(label, "env") == 0 || strcmp(label, "file") == 0) {
        au_note(a, 0, "\"%s\" is not stored by pic: %s", label,
                strcmp(label, "env") == 0 ? "unset the variable in the shell that starts pic." : "remove it from models.json.");
        return;
    }
    if (!confirmed) {
        (void)snprintf(a->au.confirm, sizeof a->au.confirm, "%s", row->id);
        au_note(a, 0, "Remove %s's \"%s\"? y: remove \xc2\xb7 any other key: keep", provider, label);
        return;
    }
    (void)snprintf(name, sizeof name, strcmp(label, "default") == 0 ? "%s" : "%s:%s", provider, label);
    switch (pic_cred_logout(name)) {
    case 1:
        au_note(a, 0, "Removed %s's \"%s\".", provider, label);
        break;
    case 0:
        au_note(a, 0, "%s's \"%s\" was already gone.", provider, label);
        break;
    default:
        au_note(a, 1, "%s%scould not write ~/.pic/pic.sqlite", "", "");
    }
    a->key_seg_at = 0;
    au_build(a);
}

typedef struct {
    const char *label;
    char name[PIC_CRED_NAME_CAP];
} entry_name_find;

static int entry_name_of(void *ctx, const pic_cred_entry *e) {
    entry_name_find *f = ctx;
    if (strcmp(e->label, f->label) == 0) {
        (void)snprintf(f->name, sizeof f->name, "%s", e->name);
        return 1;
    }
    return 0;
}

/* b, e, or u's line: what is typed so far. */
static void au_bind_note(app *a) {
    const char *label = strchr(a->au.bind, ' ');
    char note[sizeof a->au.p.note];
    if (a->au.mode == 'e') {
        (void)snprintf(note, sizeof note, "\"%s\" expires: %s_   a date (2027-01-31), 30d or never \xc2\xb7 enter: save \xc2\xb7 esc: cancel",
                       label ? label + 1 : "", a->au.text);
    } else if (a->au.mode == 'u') {
        (void)snprintf(note, sizeof note, "\"%s\" budget: %s_   amount (50, 50/mo, 100 total) or none \xc2\xb7 enter: save \xc2\xb7 esc: cancel",
                       label ? label + 1 : "", a->au.text);
    } else {
        (void)snprintf(note, sizeof note, "Models for \"%s\": %s_   enter: save (a rule it has: remove) \xc2\xb7 esc: cancel",
                       label ? label + 1 : "", a->au.text);
    }
    (void)snprintf(a->au.p.note, sizeof a->au.p.note, "%s", note);
    a->au.p.note_err = 0;
}

/* Enter on b's line: the rule saved, or removed when the key has that rule already. */
static void au_bind_save(app *a) {
    char provider[PIC_CRED_PROVIDER_CAP], label[PIC_CRED_LABEL_CAP], err[300];
    const char *sp = strchr(a->au.bind, ' ');
    int has = 0, rc;
    pic_model m;
    (void)snprintf(provider, sizeof provider, "%.*s", sp ? (int)(sp - a->au.bind) : 0, a->au.bind);
    (void)snprintf(label, sizeof label, "%s", sp ? sp + 1 : "");
    a->au.bind[0] = '\0';
    for (int i = 0; i < a->au.nrules; i++) {
        has |= strcmp(a->au.rules[i].pattern, a->au.text) == 0 && strcmp(a->au.rules[i].label, label) == 0;
    }
    if (key_provider_model(provider, &m) != 0) {
        return;
    }
    rc = pic_cred_rule_set(provider, a->au.text, has ? NULL : label, m.key_env, m.key_literal, err, sizeof err);
    au_build(a);
    a->key_seg_at = 0;
    if (rc < 0) {
        au_note(a, 1, "%s%s", err, "");
    } else if (has) {
        au_note(a, 0, "Removed the rule for %s.%s", a->au.text, "");
    } else {
        au_note(a, 0, "%s uses \"%s\" from the next request.", a->au.text, label);
    }
}

/* Enter on e's line: the expiry recorded for the row's key. */
static void au_expiry_save(app *a) {
    char provider[PIC_CRED_PROVIDER_CAP], label[PIC_CRED_LABEL_CAP];
    const char *sp = strchr(a->au.bind, ' ');
    const tui_setting *row = tui_settings_get(&a->au.l, a->au.bind);
    pic_model m;
    entry_name_find f;
    long long ms = 0;
    (void)snprintf(provider, sizeof provider, "%.*s", sp ? (int)(sp - a->au.bind) : 0, a->au.bind);
    (void)snprintf(label, sizeof label, "%s", sp ? sp + 1 : "");
    a->au.bind[0] = '\0';
    (void)row;
    memset(&f, 0, sizeof f);
    f.label = label;
    if (key_provider_model(provider, &m) != 0 ||
        pic_cred_expiry_parse(a->au.text, key_wall_ms(), &ms) != 0) {
        au_note(a, 1, "%s%snot saved: a date (2027-01-31), a number of days (30d) or never", "", "");
        return;
    }
    (void)pic_cred_entries(provider, m.key_env, m.key_literal, entry_name_of, &f);
    if (!f.name[0] || pic_cred_expiry_set(f.name, ms, "recorded") != 0) {
        au_note(a, 1, "%s%snot saved: pic could not write ~/.pic/pic.sqlite", "", "");
        return;
    }
    a->key_seg_at = 0;
    au_build(a);
    au_note(a, 0, ms ? "The expiry of \"%s\" is recorded%s." : "No expiry is recorded for \"%s\"%s.", label, "");
}

/* Enter on u's line: the local spend cap recorded for the row's key. */
static void au_budget_save(app *a) {
    char provider[PIC_CRED_PROVIDER_CAP], label[PIC_CRED_LABEL_CAP], period[16] = "monthly", amt_s[32];
    const char *sp = strchr(a->au.bind, ' ');
    pic_model m;
    entry_name_find f;
    double amount = 0.0;
    (void)snprintf(provider, sizeof provider, "%.*s", sp ? (int)(sp - a->au.bind) : 0, a->au.bind);
    (void)snprintf(label, sizeof label, "%s", sp ? sp + 1 : "");
    a->au.bind[0] = '\0';
    memset(&f, 0, sizeof f);
    f.label = label;
    if (key_provider_model(provider, &m) != 0 || pic_cred_budget_parse(a->au.text, &amount, period, sizeof period) != 0) {
        au_note(a, 1, "%s%snot saved: enter a dollar amount (50, 50/mo, 100 total) or none", "", "");
        return;
    }
    (void)pic_cred_entries(provider, m.key_env, m.key_literal, entry_name_of, &f);
    if (!f.name[0] || pic_cred_budget_set(f.name, amount, period) != 0) {
        au_note(a, 1, "%s%snot saved: pic could not write ~/.pic/pic.sqlite", "", "");
        return;
    }
    a->au.spend_at = 0;
    au_build(a);
    if (amount > 0.0) {
        (void)snprintf(amt_s, sizeof amt_s, "$%.2f %s", amount, period);
        au_note(a, 0, "Budget cap for \"%s\" set to %s.", label, amt_s);
    } else {
        au_note(a, 0, "Budget cap cleared for \"%s\"%s.", label, "");
    }
}

static void au_bind_key(app *a, const tui_key *k) {
    size_t n = strlen(a->au.text);
    if (k->kind == TUI_KEY_ESC || k->kind == TUI_KEY_CTRL_C) {
        a->au.bind[0] = '\0';
        a->au.p.note[0] = '\0';
        return;
    }
    if (k->kind == TUI_KEY_ENTER) {
        if (a->au.mode == 'e') {
            au_expiry_save(a);
        } else if (a->au.mode == 'u') {
            au_budget_save(a);
        } else {
            au_bind_save(a);
        }
        return;
    }
    if (k->kind == TUI_KEY_BACKSPACE && n > 0) {
        a->au.text[n - 1] = '\0';
    } else if (k->kind == TUI_KEY_CHAR && n + strlen(k->text) < sizeof a->au.text &&
               ((unsigned char)k->text[0] > ' ' || (a->au.mode == 'u' && k->text[0] == ' '))) {
        (void)snprintf(a->au.text + n, sizeof a->au.text - n, "%s", k->text);
    }
    au_bind_note(a);
}

/* Every key while /auth is open: none reaches the editor or the running request. */
static void au_key(app *a, const tui_key *k) {
    tui_panel_act act;
    char c = k->kind == TUI_KEY_CHAR && k->text[1] == '\0' ? k->text[0] : 0;
    a->esc_at = 0;
    a->ctrl_c_at = 0;
    if (k->kind == TUI_KEY_MOUSE) {
        int line, col, hit = tui_render_hit(a->r, k->mx, k->my, &line, &col);
        if (hit == TUI_HIT_VIEW) {
            return;
        }
        if (k->mouse == TUI_MOUSE_WHEEL) {
            tui_key step = {.kind = k->button < 0 ? TUI_KEY_UP : TUI_KEY_DOWN};
            (void)tui_panel_key(&a->au.p, &a->au.l, &step, &act);
        } else if (k->mouse == TUI_MOUSE_PRESS && k->button == 0 && line >= 0) {
            (void)tui_panel_click(&a->au.p, &a->au.l, (size_t)line);
        }
        return;
    }
    if (a->au.bind[0]) { /* b: typing a pattern */
        au_bind_key(a, k);
        return;
    }
    if (a->au.confirm[0]) { /* d asked: y removes, anything else keeps */
        int yes = c == 'y' && strcmp(a->au.confirm, a->au.p.sel) == 0;
        a->au.confirm[0] = '\0';
        a->au.p.note[0] = '\0';
        if (yes) {
            au_remove(a, 1);
        }
        return;
    }
    a->au.p.note[0] = '\0';
    switch (k->kind) {
    case TUI_KEY_UP:
    case TUI_KEY_DOWN:
    case TUI_KEY_PAGEUP:
    case TUI_KEY_PAGEDOWN:
    case TUI_KEY_HOME:
    case TUI_KEY_END:
    case TUI_KEY_CTRL_HOME:
    case TUI_KEY_CTRL_END: (void)tui_panel_key(&a->au.p, &a->au.l, k, &act); return;
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C: au_close(a); return;
    case TUI_KEY_ENTER: au_fix(a); return;
    default: break;
    }
    if (c == 'a') {
        au_close(a);
        login_picker(a);
    } else if (c == 'd') {
        au_remove(a, 0);
    } else if (c == 'c') {
        const char *check[] = {"auth", "status", "--check", "--refresh", NULL};
        if (keychk_setting_offline(a)) {
            au_note(a, 0, "%s%sOffline is on, so checks are off; rows show what was last known.", "", "");
        } else {
            a->au.spend_at = 0;
            (void)keychk_start(a, check, 12000);
            au_note(a, 0, "%s%sChecking every key; rows change as providers answer.", "", "");
        }
    } else if (c == 'm') {
        au_close(a);
        open_models(a, NULL);
    } else if (c == 'b') {
        const tui_setting *row = tui_settings_get(&a->au.l, a->au.p.sel);
        const char *sp = row ? strchr(row->id, ' ') : NULL;
        if (row && strncmp(row->id, "ep:", 3) == 0) {
            au_note(a, 0, "%s%sManaged endpoint status is read-only (rules apply to local keys).", "", "");
        } else if (!sp) {
            au_note(a, 0, "%s%sChoose a key first: b gives it a family of models.", "", "");
        } else {
            (void)snprintf(a->au.bind, sizeof a->au.bind, "%s", row->id);
            (void)snprintf(a->au.text, sizeof a->au.text, "%.*s/", (int)(sp - row->id), row->id);
            a->au.mode = 'b';
            au_bind_note(a);
        }
    } else if (c == 'e') {
        const tui_setting *row = tui_settings_get(&a->au.l, a->au.p.sel);
        if (row && strncmp(row->id, "ep:", 3) == 0) {
            au_note(a, 0, "%s%sManaged endpoint status is read-only (expiry applies to local keys).", "", "");
        } else if (!row || !strchr(row->id, ' ')) {
            au_note(a, 0, "%s%sChoose a key first: e records when it expires.", "", "");
        } else {
            (void)snprintf(a->au.bind, sizeof a->au.bind, "%s", row->id);
            a->au.text[0] = '\0';
            a->au.mode = 'e';
            au_bind_note(a);
        }
    } else if (c == 'u') {
        const tui_setting *row = tui_settings_get(&a->au.l, a->au.p.sel);
        if (row && strncmp(row->id, "ep:", 3) == 0) {
            au_note(a, 0, "%s%sManaged endpoint status is read-only (budgets apply to local keys).", "", "");
        } else if (!row || !strchr(row->id, ' ')) {
            au_note(a, 0, "%s%sChoose a key first: u sets a local spend cap.", "", "");
        } else {
            (void)snprintf(a->au.bind, sizeof a->au.bind, "%s", row->id);
            a->au.text[0] = '\0';
            a->au.mode = 'u';
            au_bind_note(a);
        }
    }
}

/* Each turn of the loop: the open list is read again now and then, as checks answer. */
static void au_tick(app *a) {
    if (a->au.on && now_ms() - a->au.at >= 1000) {
        au_build(a);
    }
}

/* ---- /mcp: the MCP servers, in the settings panel's frame -------------------------------------
 * One row a server, those that need attention first, then the connected ones, then the ones turned
 * off, each with its tool count and MCP revision or its error, and the row's keys; and a row to add
 * one. Every answer is an RPC command (get_mcp_servers and the rest), so another client can show the
 * same. Opening it lists every server again in a `pic mcp list` child; the rows fill in as it goes. */

static void mc_note(app *a, int err, const char *fmt, const char *x, const char *y) {
    (void)snprintf(a->mc.p.note, sizeof a->mc.p.note, fmt, x, y);
    a->mc.p.note_err = err;
}

/* The rows of the server a->mc.server's tools, from DATA (get_mcp_servers'): each with its
 * exposure, those left out last. */
static void mc_build_tools(app *a, const char *data) {
    sqlite3_stmt *q = NULL;
    size_t cap = 0;
    int shown = 0, hidden = 0;
    if (data && cl_db && sqlite3_prepare_v2(cl_db,
                                            "SELECT json_extract(t.value, '$.tool'), json_extract(t.value, '$.name'),"
                                            " json_extract(t.value, '$.readOnly'), json_extract(t.value, '$.exposure'),"
                                            " json_extract(s.value, '$.source')"
                                            " FROM json_each(?1, '$.servers') s, json_each(s.value, '$.tools') t"
                                            " WHERE json_extract(s.value, '$.name') = ?2"
                                            " ORDER BY json_extract(t.value, '$.exposure') = 'hidden', t.key",
                                            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, a->mc.server, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *tool = (const char *)sqlite3_column_text(q, 0), *name = (const char *)sqlite3_column_text(q, 1),
                       *x = (const char *)sqlite3_column_text(q, 3), *source = (const char *)sqlite3_column_text(q, 4);
            int ro = sqlite3_column_int(q, 2), off = x && strcmp(x, "hidden") == 0,
                project = source && strcmp(source, "user") != 0;
            char buf[400];
            tui_setting *row;
            if (!tool || !name) {
                continue;
            }
            if (a->mc.l.n == cap) {
                size_t more = cap ? 2 * cap : 8;
                tui_setting *grown = realloc(a->mc.l.s, more * sizeof *grown);
                if (!grown) {
                    break;
                }
                a->mc.l.s = grown;
                cap = more;
            }
            row = &a->mc.l.s[a->mc.l.n++];
            memset(row, 0, sizeof *row);
            row->id = strdup(tool);
            row->key = strdup("");
            row->kind = strdup("info");
            row->def = strdup("");
            row->def_label = strdup(x ? x : "");
            row->group = strdup(off ? "Left out" : "Offered");
            row->name = strdup(tool);
            (void)snprintf(buf, sizeof buf, "%s%s", x ? x : "direct", ro ? " \xc2\xb7 read-only" : "");
            row->value = strdup(buf);
            row->valid = 1;
            (void)snprintf(buf, sizeof buf, "%s: %s", name,
                           x && strcmp(x, "deferred") == 0   ? "declared once tool_search finds it"
                           : x && strcmp(x, "codemode") == 0 ? "called from codemode scripts"
                           : off                             ? "not offered"
                                                             : "declared in every request");
            row->description = strdup(buf);
            row->applies = strdup(project ? "esc: the servers (the project's file sets its tools' exposure)"
                                  : off   ? "e: offer it \xc2\xb7 esc: the servers"
                                          : "e: leave it out \xc2\xb7 esc: the servers");
            if (off) {
                hidden++;
            } else {
                shown++;
            }
        }
    }
    sqlite3_finalize(q);
    (void)snprintf(a->mc.head, sizeof a->mc.head, "%s \xc2\xb7 %d tool%s offered \xc2\xb7 %d left out", a->mc.server, shown,
                   shown == 1 ? "" : "s", hidden);
    a->mc.at = now_ms();
}

static void login_store_then(app *a, int key_step);

/* The rows again from get_mcp_servers; the selected row stays. */
static void mc_build(app *a) {
    char *data = cl_ask("get_mcp_servers", "", NULL, 0);
    sqlite3_stmt *q = NULL;
    size_t cap = 0;
    int servers = 0, tools = 0, bad = 0, need_auth = 0;
    tui_settings_free(&a->mc.l);
    if (a->mc.server[0]) {
        mc_build_tools(a, data);
        free(data);
        return;
    }
    if (data && cl_db && sqlite3_prepare_v2(cl_db,
                                            "SELECT json_extract(value, '$.name'), json_extract(value, '$.source'),"
                                            " json_extract(value, '$.transport'),"
                                            " coalesce(json_extract(value, '$.url'), json_extract(value, '$.command'), ''),"
                                            " json_extract(value, '$.enabled'), json_extract(value, '$.error'),"
                                            " coalesce(json_extract(value, '$.era'), ''), json_array_length(value, '$.tools'),"
                                            " json_extract(value, '$.description'),"
                                            " coalesce(json_extract(value, '$.auth'), 'none')"
                                            " FROM json_each(?1, '$.servers')"
                                            " ORDER BY CASE WHEN json_extract(value, '$.enabled')"
                                            "  AND json_extract(value, '$.auth') = 'needs_auth' THEN 0"
                                            " WHEN json_extract(value, '$.enabled') AND json_extract(value, '$.error')"
                                            "  IS NOT NULL THEN 1"
                                            " WHEN json_extract(value, '$.enabled') THEN 2 ELSE 3 END,"
                                            " json_extract(value, '$.name')",
                                            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(q, 0), *source = (const char *)sqlite3_column_text(q, 1),
                       *transport = (const char *)sqlite3_column_text(q, 2),
                       *where = (const char *)sqlite3_column_text(q, 3), *error = (const char *)sqlite3_column_text(q, 5),
                       *era = (const char *)sqlite3_column_text(q, 6), *desc = (const char *)sqlite3_column_text(q, 8),
                       *auth = (const char *)sqlite3_column_text(q, 9);
            int on = sqlite3_column_int(q, 4), n = sqlite3_column_int(q, 7), project = source && strcmp(source, "user") != 0,
                is_http = transport && strcmp(transport, "http") == 0,
                needs_auth = auth && strcmp(auth, "needs_auth") == 0,
                signed_in = auth && strcmp(auth, "signed_in") == 0;
            char buf[700];
            tui_setting *row;
            if (!name) {
                continue;
            }
            if (a->mc.l.n == cap) {
                size_t more = cap ? 2 * cap : 8;
                tui_setting *grown = realloc(a->mc.l.s, more * sizeof *grown);
                if (!grown) {
                    break;
                }
                a->mc.l.s = grown;
                cap = more;
            }
            row = &a->mc.l.s[a->mc.l.n++];
            memset(row, 0, sizeof *row);
            row->id = strdup(name);
            row->key = strdup("");
            row->kind = strdup("info");
            row->def = strdup("");
            row->def_label = strdup(is_http ? "http" : "stdio");
            row->group = strdup(on && needs_auth ? "Needs sign-in" : on && error ? "Needs attention" : on ? "Servers" : "Turned off");
            (void)snprintf(buf, sizeof buf, "%s%s", name, project ? "  (project)" : "");
            row->name = strdup(buf);
            if (!on) {
                (void)snprintf(buf, sizeof buf, "off \xc2\xb7 %d tool%s", n, n == 1 ? "" : "s");
            } else if (needs_auth) {
                if (n > 0) {
                    (void)snprintf(buf, sizeof buf, "! needs sign-in \xc2\xb7 %d tool%s saved", n, n == 1 ? "" : "s");
                } else {
                    (void)snprintf(buf, sizeof buf, "! needs sign-in");
                }
            } else if (error) {
                (void)snprintf(buf, sizeof buf, "! not connected \xc2\xb7 %d tool%s saved", n, n == 1 ? "" : "s");
            } else if (signed_in) {
                (void)snprintf(buf, sizeof buf, "%d tool%s \xc2\xb7 MCP %s \xc2\xb7 signed in", n, n == 1 ? "" : "s",
                               era[0] ? era : "?");
            } else {
                (void)snprintf(buf, sizeof buf, "%d tool%s \xc2\xb7 MCP %s", n, n == 1 ? "" : "s", era[0] ? era : "?");
            }
            row->value = strdup(buf);
            row->valid = !(on && (error || needs_auth));
            (void)snprintf(buf, sizeof buf, "%s%s%s%s%s", where, error && on ? ": " : desc ? ": " : "",
                           error && on ? error : desc ? desc : "", project ? " From " : "", project ? source : "");
            row->description = strdup(buf);
            if (is_http && needs_auth) {
                row->applies = strdup(project ? "l: sign in \xc2\xb7 enter: its tools \xc2\xb7 r: reconnect (the project's file decides the rest)"
                                      : on    ? "l: sign in \xc2\xb7 enter: its tools \xc2\xb7 r: reconnect \xc2\xb7 e: turn off \xc2\xb7 d: remove"
                                              : "e: turn on \xc2\xb7 l: sign in \xc2\xb7 d: remove");
            } else if (is_http && signed_in) {
                row->applies = strdup(project ? "enter: its tools \xc2\xb7 o: sign out \xc2\xb7 r: reconnect (the project's file decides the rest)"
                                      : on    ? "enter: its tools \xc2\xb7 o: sign out \xc2\xb7 r: reconnect \xc2\xb7 e: turn off \xc2\xb7 d: remove"
                                              : "e: turn on \xc2\xb7 o: sign out \xc2\xb7 d: remove");
            } else if (is_http) {
                row->applies = strdup(project ? "enter: its tools \xc2\xb7 l: sign in \xc2\xb7 r: reconnect (the project's file decides the rest)"
                                      : on    ? "enter: its tools \xc2\xb7 l: sign in \xc2\xb7 r: reconnect \xc2\xb7 e: turn off \xc2\xb7 d: remove"
                                              : "e: turn on \xc2\xb7 d: remove");
            } else {
                row->applies = strdup(project ? "enter: its tools \xc2\xb7 r: reconnect (the project's file decides the rest)"
                                      : on    ? "enter: its tools \xc2\xb7 r: reconnect \xc2\xb7 e: turn off \xc2\xb7 d: remove"
                                              : "e: turn on \xc2\xb7 d: remove");
            }
            servers++;
            tools += on ? n : 0;
            if (on && needs_auth) {
                need_auth++;
            } else if (on && error) {
                bad++;
            }
        }
    }
    sqlite3_finalize(q);
    free(data);
    if (a->mc.l.n == cap) {
        tui_setting *grown = realloc(a->mc.l.s, (cap + 1) * sizeof *grown);
        if (grown) {
            a->mc.l.s = grown;
            cap++;
        }
    }
    if (a->mc.l.n < cap) {
        tui_setting *row = &a->mc.l.s[a->mc.l.n++];
        memset(row, 0, sizeof *row);
        row->id = strdup("+");
        row->key = strdup("");
        row->kind = strdup("info");
        row->def = strdup("");
        row->def_label = strdup("");
        row->group = strdup("");
        row->name = strdup("+ add a server");
        row->value = strdup("");
        row->valid = 1;
        row->description = strdup("A URL, a command or an mcpServers snippet, as pic mcp add takes them.");
        row->applies = strdup("enter: type /mcp add ...");
    }
    {
        char auth_s[48] = "", bad_s[48] = "";
        if (need_auth) {
            (void)snprintf(auth_s, sizeof auth_s, " \xc2\xb7 %d need%s sign-in", need_auth, need_auth == 1 ? "s" : "");
        }
        if (bad) {
            (void)snprintf(bad_s, sizeof bad_s, " \xc2\xb7 %d not connected", bad);
        }
        (void)snprintf(a->mc.head, sizeof a->mc.head, "%d server%s \xc2\xb7 %d tool%s%s%s%s", servers,
                       servers == 1 ? "" : "s", tools, tools == 1 ? "" : "s", auth_s, bad_s,
                       a->mc.busy ? " \xc2\xb7 connecting\xe2\x80\xa6" : "");
    }
    a->mc.at = now_ms();
}

/* Lists every server again in the background: a pic mcp list child. */
static void mc_refresh(app *a) {
    const char *args[] = {"mcp", "list", NULL};
    if (a->mc.busy) {
        return;
    }
    if (spawn(a, &a->mc.c, args) == 0) {
        a->mc.busy = 1;
    }
    mc_build(a);
}

static void mc_close(app *a) {
    a->mc.on = 0;
    a->mc.confirm[0] = '\0';
    a->mc.server[0] = '\0';
    tui_settings_free(&a->mc.l);
}

static const char mc_hint[] = "l/o: sign in/out \xc2\xb7 r: reconnect \xc2\xb7 e: on/off \xc2\xb7 d: remove \xc2\xb7 a: add";

/* Into a server's tools (NAME), or back to the servers (NULL) with that server selected. */
static void mc_view(app *a, const char *name) {
    char back[sizeof a->mc.server];
    (void)snprintf(back, sizeof back, "%s", a->mc.server);
    (void)snprintf(a->mc.server, sizeof a->mc.server, "%s", name ? name : "");
    (void)snprintf(a->mc.p.sel, sizeof a->mc.p.sel, "%s", name ? "" : back);
    a->mc.p.top = 0;
    a->mc.p.title = name ? "MCP tools" : "MCP servers";
    a->mc.p.hint = name ? "e: leave out or offer \xc2\xb7 esc: the servers" : mc_hint;
    mc_build(a);
}

static void mc_open(app *a) {
    memset(&a->mc.p, 0, sizeof a->mc.p);
    a->mc.p.title = "MCP servers";
    a->mc.p.head = a->mc.head;
    a->mc.p.hint = mc_hint;
    a->mc.confirm[0] = '\0';
    a->mc.server[0] = '\0';
    a->mc.on = 1;
    mc_refresh(a);
}

/* The words of ARG as a shell splits them (quotes and backslashes), as a JSON array, malloc'd. */
static char *mc_split(const char *arg) {
    sqlite3_str *t = sqlite3_str_new(NULL), *w = NULL;
    char *res, *out;
    int any = 0;
    sqlite3_str_appendall(t, "[");
    for (const char *p = arg;;) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        w = sqlite3_str_new(NULL);
        while (*p && *p != ' ' && *p != '\t') {
            if (*p == '\'') {
                for (p++; *p && *p != '\''; p++) {
                    sqlite3_str_appendchar(w, 1, *p);
                }
                p += *p == '\'';
            } else if (*p == '"') {
                for (p++; *p && *p != '"'; p++) {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) {
                        p++;
                    }
                    sqlite3_str_appendchar(w, 1, *p);
                }
                p += *p == '"';
            } else {
                if (*p == '\\' && p[1]) {
                    p++;
                }
                sqlite3_str_appendchar(w, 1, *p++);
            }
        }
        res = sqlite3_str_finish(w);
        if (any) {
            sqlite3_str_appendchar(t, 1, ',');
        }
        cl_quote_to(t, res ? res : "");
        sqlite3_free(res);
        any = 1;
    }
    sqlite3_str_appendall(t, "]");
    res = sqlite3_str_finish(t);
    out = res ? strdup(res) : NULL;
    sqlite3_free(res);
    return out;
}

/* /mcp add ARGS: saved and listed, as pic mcp add does it (this waits for the server). */
static void mc_add(app *a, const char *args) {
    char err[PIC_ERR_CAP] = "", *words = mc_split(args), *members = NULL, *data = NULL, *say = NULL;
    size_t n;
    if (!words) {
        return;
    }
    n = strlen(words) + 16;
    if ((members = malloc(n))) {
        (void)snprintf(members, n, "\"args\":%s", words);
        data = cl_ask("add_mcp_server", members, err, sizeof err);
    }
    if (!data) {
        notice(a, RED, "pic: %s", err[0] ? err : "the server was not added");
    } else if ((say = cl_sql("SELECT group_concat(CASE WHEN json_extract(value, '$.error') IS NULL THEN 'Added ' ||"
                             " json_extract(value, '$.name') || ': ' || json_extract(value, '$.count') || ' tools, MCP ' ||"
                             " json_extract(value, '$.era') ELSE 'Added ' || json_extract(value, '$.name') ||"
                             " ', but it could not be reached: ' || json_extract(value, '$.error') END, '; ')"
                             " FROM json_each(?1, '$.servers')",
                             data, NULL))) {
        notice(a, strstr(say, "could not be reached") ? RED : DIM, "%s. Its tools reach requests from the next one.", say);
    }
    free(say);
    free(data);
    free(members);
    free(words);
    if (a->mc.on) {
        mc_build(a);
    }
}

static void mc_login_begin(app *a, const char *name, int no_browser) {
    if (a->mc.on) {
        mc_close(a);
    }
    login_end(a);
    (void)snprintf(a->lg_provider, sizeof a->lg_provider, "%s", name);
    a->lg_oauth = 1;
    a->lg_mcp = 1;
    a->lg_mcp_nobrowser = no_browser;
    login_store_then(a, 0);
}

static void mc_logout(app *a, const char *name, int in_panel) {
    char err[PIC_ERR_CAP] = "", *m = cl_member("name", name), *data = NULL;
    data = m ? cl_ask("logout_mcp_server", m, err, sizeof err) : NULL;
    free(m);
    if (!data) {
        if (in_panel) {
            mc_note(a, 1, "%s%s", err[0] ? err : "pic could not answer", "");
        } else {
            notice(a, RED, "pic: %s", err[0] ? err : "pic could not answer");
        }
    } else {
        int removed = jnum(a, data, "$.removed") > 0 || strstr(data, "\"removed\":true") != NULL;
        if (in_panel) {
            mc_note(a, 0, removed ? "Signed out of %s.%s" : "No OAuth sign-in is stored for %s.%s", name, "");
        } else {
            notice(a, DIM, removed ? "Signed out of MCP server %s." : "No OAuth sign-in is stored for %s.", name);
        }
    }
    free(data);
    if (a->mc.on) {
        mc_build(a);
    }
}

static void mc_command(app *a, const char *arg) {
    if (strncmp(arg, "add", 3) == 0 && (arg[3] == ' ' || arg[3] == '\0')) {
        if (!arg[3] || !arg[4 + strspn(arg + 4, " ")]) {
            notice(a, RED, "/mcp add takes pic mcp add's arguments: NAME URL, or NAME -- COMMAND [ARGS...]");
            return;
        }
        mc_add(a, arg + 4);
        return;
    }
    if (strncmp(arg, "login", 5) == 0 && (arg[5] == ' ' || arg[5] == '\0')) {
        const char *p = arg + 5;
        char name[128] = "";
        int no_browser = 0;
        while (*p) {
            size_t n;
            p += strspn(p, " \t");
            if (!*p) {
                break;
            }
            n = strcspn(p, " \t");
            if (n == 12 && strncmp(p, "--no-browser", 12) == 0) {
                no_browser = 1;
            } else if (!name[0] && n < sizeof name) {
                (void)snprintf(name, sizeof name, "%.*s", (int)n, p);
            } else {
                notice(a, RED, "/mcp login NAME [--no-browser]");
                return;
            }
            p += n;
        }
        if (!name[0]) {
            notice(a, RED, "/mcp login NAME [--no-browser]");
            return;
        }
        mc_login_begin(a, name, no_browser);
        return;
    }
    if (strncmp(arg, "logout", 6) == 0 && (arg[6] == ' ' || arg[6] == '\0')) {
        const char *p = arg + 6;
        char name[128] = "";
        p += strspn(p, " \t");
        if (!*p || strcspn(p, " \t") >= sizeof name) {
            notice(a, RED, "/mcp logout NAME");
            return;
        }
        (void)snprintf(name, sizeof name, "%.*s", (int)strcspn(p, " \t"), p);
        mc_logout(a, name, 0);
        return;
    }
    if (*arg) {
        notice(a, RED, "/mcp opens the MCP servers; /mcp add NAME URL, /mcp login NAME, /mcp logout NAME");
        return;
    }
    mc_open(a);
}

/* d, then y: forgets the selected server. */
static void mc_remove(app *a, int confirmed) {
    const tui_setting *row = tui_settings_get(&a->mc.l, a->mc.p.sel);
    char err[PIC_ERR_CAP] = "", id[200], *data;
    if (!row || strcmp(row->id, "+") == 0) {
        mc_note(a, 0, "%s%sChoose a server to remove.", "", "");
        return;
    }
    (void)snprintf(id, sizeof id, "%s", row->id);
    if (!confirmed) {
        (void)snprintf(a->mc.confirm, sizeof a->mc.confirm, "%s", id);
        mc_note(a, 0, "Remove %s and its sealed values? y: remove \xc2\xb7 any other key: keep%s", id, "");
        return;
    }
    {
        char *m = cl_member("name", id);
        data = m ? cl_ask("remove_mcp_server", m, err, sizeof err) : NULL;
        free(m);
    }
    if (!data) {
        mc_note(a, 1, "%s%s", err[0] ? err : "pic could not answer", "");
    } else {
        mc_note(a, 0, "Removed %s.%s", id, "");
    }
    free(data);
    mc_build(a);
}

/* e: turns the selected server on or off. */
static void mc_toggle(app *a) {
    const tui_setting *row = tui_settings_get(&a->mc.l, a->mc.p.sel);
    char err[PIC_ERR_CAP] = "", members[300], *data;
    sqlite3_str *t;
    char *m;
    int off;
    if (!row || strcmp(row->id, "+") == 0) {
        return;
    }
    off = strcmp(row->group, "Turned off") != 0;
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "\"name\":");
    cl_quote_to(t, row->id);
    sqlite3_str_appendf(t, ",\"enabled\":%s", off ? "false" : "true");
    m = sqlite3_str_finish(t);
    (void)snprintf(members, sizeof members, "%s", m ? m : "");
    sqlite3_free(m);
    if ((data = cl_ask("set_mcp_server_enabled", members, err, sizeof err))) {
        mc_note(a, 0, off ? "%s is off: its tools are not offered from the next request.%s"
                          : "%s is on: its tools are offered from the next request.%s",
                row->id, "");
    } else {
        mc_note(a, 1, "%s%s", err, "");
    }
    free(data);
    mc_build(a);
}

/* The selected server's tool TOOL as the user's own settings give it (userExposure), and the
 * server's own exposure as the user set it, from get_mcp_servers (malloc'd; NULL when none). */
static void mc_tool_own(app *a, const char *tool, char **own, char **server_x) {
    char *all = cl_ask("get_mcp_servers", "", NULL, 0), *key = NULL;
    sqlite3_str *k = sqlite3_str_new(NULL);
    *own = *server_x = NULL;
    sqlite3_str_appendall(k, "[");
    cl_quote_to(k, a->mc.server);
    sqlite3_str_appendall(k, ",");
    cl_quote_to(k, tool);
    sqlite3_str_appendall(k, "]");
    key = sqlite3_str_finish(k);
    if (all && key) {
        *own = cl_sql("SELECT json_extract(t.value, '$.userExposure') FROM json_each(?1, '$.servers') s,"
                      " json_each(s.value, '$.tools') t WHERE json_extract(s.value, '$.name') = json_extract(?2, '$[0]')"
                      " AND json_extract(t.value, '$.tool') = json_extract(?2, '$[1]')",
                      all, key);
        *server_x = cl_sql("SELECT json_extract(value, '$.exposure') FROM json_each(?1, '$.servers')"
                           " WHERE json_extract(value, '$.name') = json_extract(?2, '$[0]')",
                           all, key);
    }
    sqlite3_free(key);
    free(all);
}

/* Whether the selected server's TOOL is still left out of requests (its exposure, every layer's). */
static int mc_tool_hidden(app *a, const char *tool) {
    char *all = cl_ask("get_mcp_servers", "", NULL, 0), *x = NULL, *key;
    sqlite3_str *k = sqlite3_str_new(NULL);
    int hidden;
    sqlite3_str_appendall(k, "[");
    cl_quote_to(k, a->mc.server);
    sqlite3_str_appendall(k, ",");
    cl_quote_to(k, tool);
    sqlite3_str_appendall(k, "]");
    key = sqlite3_str_finish(k);
    if (all && key) {
        x = cl_sql("SELECT json_extract(t.value, '$.exposure') FROM json_each(?1, '$.servers') s,"
                   " json_each(s.value, '$.tools') t WHERE json_extract(s.value, '$.name') = json_extract(?2, '$[0]')"
                   " AND json_extract(t.value, '$.tool') = json_extract(?2, '$[1]')",
                   all, key);
    }
    hidden = x && strcmp(x, "hidden") == 0;
    sqlite3_free(key);
    free(all);
    free(x);
    return hidden;
}

/* set_mcp_tool_exposure for the selected server's TOOL: X, or null (NULL). 0, or -1 with err. */
static int mc_tool_set(app *a, const char *tool, const char *x, char *err, size_t errcap) {
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data = NULL;
    sqlite3_str_appendall(t, "\"name\":");
    cl_quote_to(t, a->mc.server);
    sqlite3_str_appendall(t, ",\"tool\":");
    cl_quote_to(t, tool);
    sqlite3_str_appendall(t, ",\"exposure\":");
    if (x) {
        cl_quote_to(t, x);
    } else {
        sqlite3_str_appendall(t, "null");
    }
    m = sqlite3_str_finish(t);
    int ok;
    data = m ? cl_ask("set_mcp_tool_exposure", m, err, errcap) : NULL;
    ok = data != NULL;
    sqlite3_free(m);
    free(data);
    return ok ? 0 : -1;
}

/* e among a server's tools: the selected one left out (an entry of the user's own, hidden), or
 * offered again in the user's own settings: its own entry removed, and only when a pattern of the
 * user's still leaves it out, an entry with the server's exposure (direct when that is hidden). A
 * tool a project's file leaves out stays out: the file decides. */
static void mc_tool_toggle(app *a) {
    const tui_setting *row = tui_settings_get(&a->mc.l, a->mc.p.sel);
    char err[PIC_ERR_CAP] = "", *own = NULL, *server_x = NULL, tool[200];
    int rc;
    if (!row) {
        return;
    }
    (void)snprintf(tool, sizeof tool, "%s", row->id);
    if (strcmp(row->group, "Left out") != 0) {
        rc = mc_tool_set(a, tool, "hidden", err, sizeof err);
    } else {
        mc_tool_own(a, tool, &own, &server_x);
        if (own && strcmp(own, "hidden") != 0) {
            mc_note(a, 1, "%s is left out by the project's file; change it there.%s", tool, "");
            free(own);
            free(server_x);
            return;
        }
        rc = mc_tool_set(a, tool, NULL, err, sizeof err);
        free(own);
        mc_tool_own(a, tool, &own, &server_x);
        if (rc == 0 && own && strcmp(own, "hidden") == 0) {
            int hidden_server = !server_x || strcmp(server_x, "hidden") == 0;
            rc = mc_tool_set(a, tool, hidden_server ? "direct" : strcmp(server_x, "codemode-deferred") == 0 ? "codemode" : server_x,
                             err, sizeof err);
        }
    }
    if (rc == 0 && strcmp(row->group, "Left out") == 0 && mc_tool_hidden(a, tool)) {
        mc_note(a, 0, "%s: offered by you; the project's file still leaves it out.%s", tool, "");
    } else if (rc == 0) {
        mc_note(a, 0, strcmp(row->group, "Left out") != 0 ? "%s is left out from the next request.%s"
                                                          : "%s is offered from the next request.%s",
                tool, "");
    } else {
        mc_note(a, 1, "%s%s", err[0] ? err : "pic could not answer", "");
    }
    free(own);
    free(server_x);
    mc_build(a);
}

/* Enter: the selected server's tools, or the add step. */
static void mc_enter(app *a) {
    const tui_setting *row = tui_settings_get(&a->mc.l, a->mc.p.sel);
    if (!row || a->mc.server[0]) {
        return;
    }
    if (strcmp(row->id, "+") == 0) {
        mc_close(a);
        tui_editor_set(a->ed, "/mcp add ");
        return;
    }
    mc_view(a, row->id);
}

/* Every key while /mcp is open: none reaches the editor or the running request. */
static void mc_key(app *a, const tui_key *k) {
    tui_panel_act act;
    char c = k->kind == TUI_KEY_CHAR && k->text[1] == '\0' ? k->text[0] : 0;
    a->esc_at = 0;
    a->ctrl_c_at = 0;
    if (k->kind == TUI_KEY_MOUSE) {
        int line, col, hit = tui_render_hit(a->r, k->mx, k->my, &line, &col);
        if (hit == TUI_HIT_VIEW) {
            return;
        }
        if (k->mouse == TUI_MOUSE_WHEEL) {
            tui_key step = {.kind = k->button < 0 ? TUI_KEY_UP : TUI_KEY_DOWN};
            (void)tui_panel_key(&a->mc.p, &a->mc.l, &step, &act);
        } else if (k->mouse == TUI_MOUSE_PRESS && k->button == 0 && line >= 0) {
            (void)tui_panel_click(&a->mc.p, &a->mc.l, (size_t)line);
        }
        return;
    }
    if (a->mc.confirm[0]) { /* d asked: y removes, anything else keeps */
        int yes = c == 'y' && strcmp(a->mc.confirm, a->mc.p.sel) == 0;
        a->mc.confirm[0] = '\0';
        a->mc.p.note[0] = '\0';
        if (yes) {
            mc_remove(a, 1);
        }
        return;
    }
    a->mc.p.note[0] = '\0';
    switch (k->kind) {
    case TUI_KEY_UP:
    case TUI_KEY_DOWN:
    case TUI_KEY_PAGEUP:
    case TUI_KEY_PAGEDOWN:
    case TUI_KEY_HOME:
    case TUI_KEY_END:
    case TUI_KEY_CTRL_HOME:
    case TUI_KEY_CTRL_END: (void)tui_panel_key(&a->mc.p, &a->mc.l, k, &act); return;
    case TUI_KEY_ESC:
        if (a->mc.server[0]) {
            mc_view(a, NULL);
        } else {
            mc_close(a);
        }
        return;
    case TUI_KEY_CTRL_C: mc_close(a); return;
    case TUI_KEY_ENTER: mc_enter(a); return;
    default: break;
    }
    if (a->mc.server[0]) { /* a server's tools: e alone */
        if (c == 'e') {
            mc_tool_toggle(a);
        }
        return;
    }
    if (c == 'a') {
        mc_close(a);
        tui_editor_set(a->ed, "/mcp add ");
    } else if (c == 'l') {
        const tui_setting *row = tui_settings_get(&a->mc.l, a->mc.p.sel);
        if (!row || strcmp(row->id, "+") == 0) {
            mc_note(a, 0, "%s%sChoose a server to sign in to.", "", "");
        } else if (!row->def_label || strcmp(row->def_label, "http") != 0) {
            mc_note(a, 1, "%s is a stdio server and does not use OAuth.%s", row->id, "");
        } else {
            char name[128];
            (void)snprintf(name, sizeof name, "%s", row->id);
            mc_login_begin(a, name, 0);
        }
    } else if (c == 'o') {
        const tui_setting *row = tui_settings_get(&a->mc.l, a->mc.p.sel);
        if (!row || strcmp(row->id, "+") == 0) {
            mc_note(a, 0, "%s%sChoose a server to sign out of.", "", "");
        } else {
            char name[128];
            (void)snprintf(name, sizeof name, "%s", row->id);
            mc_logout(a, name, 1);
        }
    } else if (c == 'd') {
        mc_remove(a, 0);
    } else if (c == 'e') {
        mc_toggle(a);
    } else if (c == 'r') {
        if (a->mc.busy) {
            mc_note(a, 0, "%s%sStill connecting; the rows change as servers answer.", "", "");
        } else {
            mc_refresh(a);
            mc_note(a, 0, "%s%sConnecting to every server; the rows change as they answer.", "", "");
        }
    }
}

/* Each turn of the loop: the listing child read and reaped, and the open list read again. */
static void mc_tick(app *a) {
    int status;
    if (a->mc.busy) {
        (void)drain(&a->mc.c);
        if (waitpid(a->mc.c.pid, &status, WNOHANG) == a->mc.c.pid) {
            (void)drain(&a->mc.c);
            if (a->mc.c.out >= 0) {
                close(a->mc.c.out);
            }
            if (a->mc.c.err >= 0) {
                close(a->mc.c.err);
            }
            free(a->mc.c.outbuf.buf);
            free(a->mc.c.errbuf.buf);
            memset(&a->mc.c, 0, sizeof a->mc.c);
            a->mc.c.out = a->mc.c.err = -1;
            a->mc.busy = 0;
            if (a->mc.on) {
                mc_build(a);
            }
            return;
        }
    }
    if (a->mc.on && now_ms() - a->mc.at >= 1000) {
        mc_build(a);
    }
}

/* ---- /agents panel, live HUD, and interactive Portal Mode ----------------------------------- */

/* Strictly <= 66 columns so tui_panel_frame never wraps hint rows or steals list height. */
static const char ag_hint[] = "enter: portal \xc2\xb7 s: steer \xc2\xb7 q: queue \xc2\xb7 x/X: stop \xc2\xb7 a/A/d: perm \xc2\xb7 r";

static void ag_note(app *a, int err, const char *fmt, const char *x, const char *y) {
    (void)snprintf(a->ag.p.note, sizeof a->ag.p.note, fmt, x ? x : "", y ? y : "");
    a->ag.p.note_err = err;
}

static void ag_kind_badge(const char *kind, const char *transport, const char *ctx_mode, char *out, size_t cap) {
    int is_sub = kind && strcmp(kind, "subagent") == 0;
    if (is_sub && ctx_mode && strcmp(ctx_mode, "fork") == 0) {
        (void)snprintf(out, cap, "subagent (fork)");
    } else if (is_sub) {
        (void)snprintf(out, cap, "subagent");
    } else if (transport && strcmp(transport, "remote") == 0) {
        (void)snprintf(out, cap, "subharness (remote)");
    } else {
        (void)snprintf(out, cap, "subharness");
    }
}

static void ag_hud_recount(app *a) {
    int running = 0, perm = 0;
    for (int i = 0; i < a->ag.hud_n; i++) {
        if (strcmp(a->ag.hud[i].state, "running") == 0) {
            running++;
        } else if (strcmp(a->ag.hud[i].state, "requires_action") == 0) {
            perm++;
        }
    }
    a->ag.running = running;
    a->ag.perm = perm;
}

static void ag_hud_remove(app *a, const char *id) {
    for (int i = 0; i < a->ag.hud_n; i++) {
        if (strcmp(a->ag.hud[i].id, id) == 0) {
            if (i + 1 < a->ag.hud_n) {
                memmove(&a->ag.hud[i], &a->ag.hud[i + 1], (size_t)(a->ag.hud_n - 1 - i) * sizeof a->ag.hud[0]);
            }
            a->ag.hud_n--;
            return;
        }
    }
}

static struct ag_hud_entry *ag_hud_upsert(app *a, const char *id) {
    char c_id[65];
    ag_sanitize_1line(id ? id : "", c_id, sizeof c_id, 64);
    if (!c_id[0]) {
        return NULL;
    }
    for (int i = 0; i < a->ag.hud_n; i++) {
        if (strcmp(a->ag.hud[i].id, c_id) == 0) {
            return &a->ag.hud[i];
        }
    }
    if (a->ag.hud_n >= (int)(sizeof a->ag.hud / sizeof a->ag.hud[0])) {
        return NULL;
    }
    struct ag_hud_entry *e = &a->ag.hud[a->ag.hud_n++];
    memset(e, 0, sizeof *e);
    (void)snprintf(e->id, sizeof e->id, "%s", c_id);
    e->start_mono_ms = now_ms();
    return e;
}

static int ag_has_running(const app *a) {
    if (a->ag.running > 0) {
        return 1;
    }
    if (a->pt.on && strcmp(a->pt.state, "running") == 0) {
        return 1;
    }
    for (int i = 0; i < a->ag.hud_n; i++) {
        if (strcmp(a->ag.hud[i].state, "running") == 0) {
            return 1;
        }
    }
    return 0;
}

static void ag_sanitize_impl(const char *src, char *out, size_t cap, size_t max_bytes, int keep_nl);

static void ag_refresh_counts(app *a, const char *data) {
    sqlite3_stmt *q = NULL;
    a->ag.hud_n = 0;
    if (data && cl_db &&
        sqlite3_prepare_v2(
            cl_db,
            "SELECT json_extract(value,'$.id'), coalesce(json_extract(value,'$.parentSession'),''),"
            " coalesce(json_extract(value,'$.kind'),'subagent'), coalesce(json_extract(value,'$.harness'),'pic'),"
            " coalesce(json_extract(value,'$.transport'),'stdio'), coalesce(json_extract(value,'$.contextMode'),'fresh'),"
            " coalesce(json_extract(value,'$.title'),''), coalesce(json_extract(value,'$.state'),''),"
            " coalesce(json_extract(value,'$.activeTool'),''), coalesce(json_extract(value,'$.pendingPermission.title'),''),"
            " coalesce(json_extract(value,'$.toolCount'),0), coalesce(json_extract(value,'$.startedMs'),0),"
            " coalesce(json_extract(value,'$.updatedMs'),0), coalesce(json_extract(value,'$.costUsd'),0.0),"
            " coalesce(json_extract(value,'$.hasCost'),0), coalesce(json_extract(value,'$.contextUsed'),0),"
            " coalesce(json_extract(value,'$.contextSize'),0)"
            " FROM json_each(?1, '$.subagents')"
            " WHERE json_extract(value,'$.state') IN ('running', 'requires_action')"
            " ORDER BY CASE json_extract(value,'$.state') WHEN 'requires_action' THEN 0 ELSE 1 END,"
            " coalesce(json_extract(value,'$.startedMs'), 0) ASC",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *id = (const char *)sqlite3_column_text(q, 0);
            struct ag_hud_entry *e;
            if (!id || !*id || !(e = ag_hud_upsert(a, id))) {
                continue;
            }
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 1), e->parent_session, sizeof e->parent_session, sizeof e->parent_session - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 2), e->kind, sizeof e->kind, sizeof e->kind - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 3), e->harness, sizeof e->harness, sizeof e->harness - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 4), e->transport, sizeof e->transport, sizeof e->transport - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 5), e->context_mode, sizeof e->context_mode, sizeof e->context_mode - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 6), e->title, sizeof e->title, sizeof e->title - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 7), e->state, sizeof e->state, sizeof e->state - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 8), e->active_tool, sizeof e->active_tool, sizeof e->active_tool - 1, 0);
            ag_sanitize_impl((const char *)sqlite3_column_text(q, 9), e->perm_title, sizeof e->perm_title, sizeof e->perm_title - 1, 0);
            e->tool_count = sqlite3_column_int(q, 10);
            e->started_ms = sqlite3_column_int64(q, 11);
            e->updated_ms = sqlite3_column_int64(q, 12);
            e->cost_usd = sqlite3_column_double(q, 13);
            e->has_cost = sqlite3_column_int(q, 14);
            e->ctx_used = sqlite3_column_int64(q, 15);
            e->ctx_size = sqlite3_column_int64(q, 16);
        }
    }
    sqlite3_finalize(q);
    ag_hud_recount(a);
}

static void ag_fetch_counts(app *a) {
    if (!a->conversation[0]) {
        a->ag.hud_n = 0;
        a->ag.running = 0;
        a->ag.perm = 0;
        return;
    }
    char *data = cl_ask("get_subagents", "", NULL, 0);
    if (data) {
        ag_refresh_counts(a, data);
        free(data);
    }
}

static void ag_mark(app *a, char *out, size_t cap) {
    out[0] = '\0';
    if (a->ag.running > 0 && a->ag.perm > 0) {
        (void)snprintf(out, cap, "agents: %d running, %d perm", a->ag.running, a->ag.perm);
    } else if (a->ag.perm > 0) {
        (void)snprintf(out, cap, "agents: %d perm", a->ag.perm);
    } else if (a->ag.running > 0) {
        (void)snprintf(out, cap, "agents: %d running", a->ag.running);
    }
}

static void ag_hud_lines(app *a, tui_lines *tail, const char *spinner) {
    int max_show = 4;
    int total = a->ag.hud_n;
    int order[16], ord_n = 0;
    int show, extra;
    long long wall = key_wall_ms();
    long mono = now_ms();
    if (total <= 0) {
        return;
    }
    /* Always prioritize requires_action rows first so permission prompts are never hidden under +N more. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < total && ord_n < 16; i++) {
            int is_perm = strcmp(a->ag.hud[i].state, "requires_action") == 0;
            if ((pass == 0 && is_perm) || (pass == 1 && !is_perm)) {
                order[ord_n++] = i;
            }
        }
    }
    show = ord_n > max_show ? max_show : ord_n;
    extra = ord_n > max_show ? ord_n - max_show : 0;
    for (int i = 0; i < show; i++) {
        const struct ag_hud_entry *e = &a->ag.hud[order[i]];
        int is_perm = strcmp(e->state, "requires_action") == 0;
        int is_last = (i == show - 1 && extra == 0);
        const char *branch = is_last ? "\xe2\x94\x94\xe2\x94\x80 " : "\xe2\x94\x9c\xe2\x94\x80 ";
        char badge[32], line[640], stats[160] = "", elapsed[32] = "", clip[256];
        ag_kind_badge(e->kind, e->transport, e->context_mode, badge, sizeof badge);
        if (is_perm) {
            ag_sanitize_1line(e->perm_title[0] ? e->perm_title : "action required", clip, sizeof clip, 60);
            (void)snprintf(line, sizeof line, "%s\xe2\x9a\xa0 %-10s %-20s  Permission: %s  [ctrl+g: portal \xc2\xb7 /agents]",
                           branch, badge, e->id, clip);
            add_fit(tail, YELLOW, line, a->cols);
        } else {
            long long dt = e->started_ms > 0 && wall >= e->started_ms ? (wall - e->started_ms) : (mono - e->start_mono_ms);
            if (dt < 0) {
                dt = 0;
            }
            (void)snprintf(elapsed, sizeof elapsed, "%.1fs", (double)dt / 1000.0);
            {
                size_t sn = 0;
                if (e->tool_count > 0) {
                    sn += (size_t)snprintf(stats + sn, sizeof stats - sn, " \xc2\xb7 %d tool%s", e->tool_count,
                                           e->tool_count == 1 ? "" : "s");
                }
                sn += (size_t)snprintf(stats + sn, sizeof stats - sn, " \xc2\xb7 %s", elapsed);
                if (e->has_cost && e->cost_usd > 0.0) {
                    sn += (size_t)snprintf(stats + sn, sizeof stats - sn, " \xc2\xb7 $%.3f", e->cost_usd);
                } else if (e->ctx_size > 0 && e->ctx_used > 0) {
                    char csz[24];
                    tui_fmt_tokens(e->ctx_size, csz, sizeof csz);
                    sn += (size_t)snprintf(stats + sn, sizeof stats - sn, " \xc2\xb7 %.1f%%/%s",
                                           100.0 * (double)e->ctx_used / (double)e->ctx_size, csz);
                }
            }
            ag_sanitize_1line(e->active_tool[0] ? e->active_tool : e->title[0] ? e->title : "working\xe2\x80\xa6",
                              clip, sizeof clip, 44);
            (void)snprintf(line, sizeof line, "%s%s %-10s %-20s  %s%s", branch, spinner, badge, e->id, clip, stats);
            add_fit(tail, CYAN, line, a->cols);
        }
    }
    if (extra > 0) {
        char more[96];
        (void)snprintf(more, sizeof more, "\xe2\x94\x94\xe2\x94\x80 +%d more active (/agents or ctrl+g)", extra);
        add_fit(tail, DIM, more, a->cols);
    }
}

static int ag_append_row(app *a, size_t *cap, tui_setting **out) {
    if (a->ag.l.n == *cap) {
        size_t more = *cap ? 2 * (*cap) : 8;
        tui_setting *grown = realloc(a->ag.l.s, more * sizeof *grown);
        if (!grown) {
            return -1;
        }
        a->ag.l.s = grown;
        *cap = more;
    }
    *out = &a->ag.l.s[a->ag.l.n++];
    memset(*out, 0, sizeof **out);
    return 0;
}

static int ag_cp_steers(unsigned long cp) {
    return (cp < 0x20 && cp != 0x0a && cp != 0x09) || (cp >= 0x7f && cp <= 0x9f) || cp == 0x061c || cp == 0x200e ||
           cp == 0x200f || (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069);
}

static void ag_sanitize_impl(const char *src, char *out, size_t cap, size_t max_bytes, int keep_nl) {
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    size_t n = 0, limit;
    if (!out || !cap) {
        return;
    }
    limit = cap - 1;
    if (max_bytes > 0 && max_bytes < limit) {
        limit = max_bytes;
    }
    while (*p && n < limit) {
        if ((p[0] == 0x1b && p[1] == '[') || (p[0] == 0xc2 && p[1] == 0x9b)) {
            p += 2;
            while (*p >= 0x20 && *p <= 0x3f) {
                p++;
            }
            if (*p >= 0x40 && *p <= 0x7e) {
                p++;
            }
            continue;
        }
        if ((p[0] == 0x1b && p[1] == ']') || (p[0] == 0xc2 && p[1] == 0x9d)) {
            p += 2;
            while (*p && *p != 0x07) {
                if ((p[0] == 0x1b && p[1] == '\\') || (p[0] == 0xc2 && p[1] == 0x9c)) {
                    p += 2;
                    break;
                }
                p++;
            }
            if (*p == 0x07) {
                p++;
            }
            continue;
        }
        if (p[0] == 0xc2 && p[1] >= 0x80 && p[1] <= 0x9f) {
            p += 2;
            continue;
        }
        if (p[0] < 0x20 || p[0] == 0x7f) {
            if (keep_nl && (p[0] == '\n' || p[0] == '\t')) {
                out[n++] = (char)*p++;
                continue;
            }
            if (!keep_nl && (p[0] == '\n' || p[0] == '\r' || p[0] == '\t')) {
                if (n > 0 && out[n - 1] != ' ') {
                    out[n++] = ' ';
                }
                p++;
                continue;
            }
            p++;
            continue;
        }
        if (p[0] >= 0x80) {
            size_t clen = (p[0] >= 0xc2 && p[0] <= 0xdf && (p[1] & 0xc0) == 0x80) ? 2
                          : (p[0] >= 0xe0 && p[0] <= 0xef && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) ? 3
                          : (p[0] >= 0xf0 && p[0] <= 0xf4 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
                             (p[3] & 0xc0) == 0x80) ? 4 : 0;
            unsigned long cp = 0;
            if (clen == 0) {
                p++;
                continue;
            }
            cp = clen == 2 ? (unsigned long)(p[0] & 0x1fu)
                 : clen == 3 ? (unsigned long)(p[0] & 0x0fu)
                             : (unsigned long)(p[0] & 0x07u);
            for (size_t k = 1; k < clen; k++) {
                cp = (cp << 6) | (unsigned long)(p[k] & 0x3fu);
            }
            if (ag_cp_steers(cp)) {
                p += clen;
                continue;
            }
            if (n + clen > limit) {
                break;
            }
            memcpy(out + n, p, clen);
            n += clen;
            p += clen;
            continue;
        }
        out[n++] = (char)*p++;
    }
    out[n] = '\0';
}

/* Single-line UTF-8- and display-width-safe sanitizer: strips CSI/OSC/C0/C1/bidi, flattens
 * newlines/tabs to spaces, and truncates cleanly at MAX_COLS display columns (0: no column cap). */
static void ag_sanitize_1line(const char *src, char *out, size_t cap, size_t max_cols) {
    if (!out || !cap) {
        return;
    }
    ag_sanitize_impl(src ? src : "", out, cap, cap - 1, 0);
    if (max_cols > 0) {
        size_t fit = tui_fit(out, strlen(out), max_cols);
        out[fit] = '\0';
    }
}

static char *ag_sanitize_ml_alloc(const char *src) {
    size_t n;
    char *out;
    if (!src) {
        return NULL;
    }
    n = strlen(src);
    out = malloc(n + 1);
    if (!out) {
        return NULL;
    }
    ag_sanitize_impl(src, out, n + 1, n, 1);
    return out;
}

static void ag_build(app *a) {
    char *data = cl_ask("get_subagents", a->conversation[0] ? "" : "\"all\":true", NULL, 0);
    sqlite3_stmt *q = NULL;
    size_t cap = 0;
    int total = 0, running = 0, perm = 0;
    tui_settings_free(&a->ag.l);
    if (data) {
        ag_refresh_counts(a, data);
    }
    if (data && cl_db &&
        sqlite3_prepare_v2(
            cl_db,
            "SELECT json_extract(value,'$.id'), coalesce(json_extract(value,'$.kind'),'subagent'),"
            " coalesce(json_extract(value,'$.harness'),'pic'), coalesce(json_extract(value,'$.transport'),'stdio'),"
            " coalesce(json_extract(value,'$.contextMode'),'fresh'), coalesce(json_extract(value,'$.permissionMode'),'read-only'),"
            " coalesce(json_extract(value,'$.title'),''), coalesce(json_extract(value,'$.state'),''),"
            " coalesce(json_extract(value,'$.activeTool'),''), coalesce(json_extract(value,'$.toolCount'),0),"
            " coalesce(json_extract(value,'$.outputPreview'),''), coalesce(json_extract(value,'$.toolSummary'),''),"
            " coalesce(json_extract(value,'$.pendingPermission.title'),''),"
            " coalesce(json_extract(value,'$.error'),''), coalesce(json_extract(value,'$.costUsd'),0.0),"
            " coalesce(json_extract(value,'$.hasCost'),0), coalesce(json_extract(value,'$.contextUsed'),0),"
            " coalesce(json_extract(value,'$.contextSize'),0), coalesce(json_extract(value,'$.descendants'),'[]')"
            " FROM json_each(?1, '$.subagents')"
            " ORDER BY CASE json_extract(value,'$.state') WHEN 'requires_action' THEN 0 WHEN 'running' THEN 1"
            " WHEN 'idle' THEN 2 ELSE 3 END, coalesce(json_extract(value,'$.updatedMs'), 0) DESC",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *id = (const char *)sqlite3_column_text(q, 0);
            const char *kind = (const char *)sqlite3_column_text(q, 1);
            const char *har = (const char *)sqlite3_column_text(q, 2);
            const char *trans = (const char *)sqlite3_column_text(q, 3);
            const char *ctxm = (const char *)sqlite3_column_text(q, 4);
            const char *pmode = (const char *)sqlite3_column_text(q, 5);
            const char *title = (const char *)sqlite3_column_text(q, 6);
            const char *st = (const char *)sqlite3_column_text(q, 7);
            const char *atool = (const char *)sqlite3_column_text(q, 8);
            int tcnt = sqlite3_column_int(q, 9);
            const char *prev = (const char *)sqlite3_column_text(q, 10);
            const char *tools = (const char *)sqlite3_column_text(q, 11);
            const char *ptitle = (const char *)sqlite3_column_text(q, 12);
            const char *emsg = (const char *)sqlite3_column_text(q, 13);
            double cost = sqlite3_column_double(q, 14);
            int has_cost = sqlite3_column_int(q, 15);
            long long cused = sqlite3_column_int64(q, 16);
            long long csize = sqlite3_column_int64(q, 17);
            const char *desc = (const char *)sqlite3_column_text(q, 18);
            int is_perm = st && strcmp(st, "requires_action") == 0;
            int is_run = st && strcmp(st, "running") == 0;
            int is_idle = st && strcmp(st, "idle") == 0;
            int is_done = st && strcmp(st, "done") == 0;
            int is_fail = st && strcmp(st, "failed") == 0;
            const char *glyph = is_perm ? "\xe2\x9a\xa0" : is_run ? "\xe2\xa0\x8b" : is_done ? "\xe2\x9c\x93" : is_idle ? "\xe2\x97\x8b" : "\xe2\x9c\x97";
            tui_setting *row = NULL;
            char buf[700], badge[32];
            char c_id[65], c_har[64], c_pm[32], c_title[128], c_st[32], c_atool[128], c_prev[280], c_tools[260], c_ptitle[260], c_emsg[260];
            if (!id || !*id) {
                continue;
            }
            if (ag_append_row(a, &cap, &row) != 0) {
                break;
            }
            ag_sanitize_impl(id, c_id, sizeof c_id, sizeof c_id - 1, 0);
            ag_sanitize_impl(har ? har : "pic", c_har, sizeof c_har, sizeof c_har - 1, 0);
            ag_sanitize_impl(pmode ? pmode : "read-only", c_pm, sizeof c_pm, sizeof c_pm - 1, 0);
            ag_sanitize_impl(title ? title : "", c_title, sizeof c_title, sizeof c_title - 1, 0);
            ag_sanitize_impl(st ? st : "", c_st, sizeof c_st, sizeof c_st - 1, 0);
            ag_sanitize_impl(atool ? atool : "", c_atool, sizeof c_atool, sizeof c_atool - 1, 0);
            ag_sanitize_impl(prev ? prev : "", c_prev, sizeof c_prev, sizeof c_prev - 1, 0);
            ag_sanitize_impl(tools ? tools : "", c_tools, sizeof c_tools, sizeof c_tools - 1, 0);
            ag_sanitize_impl(ptitle ? ptitle : "", c_ptitle, sizeof c_ptitle, sizeof c_ptitle - 1, 0);
            ag_sanitize_impl(emsg ? emsg : "", c_emsg, sizeof c_emsg, sizeof c_emsg - 1, 0);
            ag_kind_badge(kind, trans, ctxm, badge, sizeof badge);
            row->id = strdup(id);
            row->key = strdup(c_st);
            row->kind = strdup("info");
            row->def = strdup("");
            row->def_label = strdup("subagent");
            row->group = strdup(is_perm ? "Needs permission" : is_run ? "Running" : is_idle ? "Idle" : "Completed");
            (void)snprintf(buf, sizeof buf, "%s %s", glyph, c_id);
            row->name = strdup(buf);
            {
                size_t vn = (size_t)snprintf(buf, sizeof buf, "%s \xc2\xb7 %s", badge, is_perm ? "PERM!" : c_st);
                if (is_run && c_atool[0] && vn < sizeof buf) {
                    char ct[128];
                    ag_sanitize_1line(c_atool, ct, sizeof ct, 36);
                    vn += (size_t)snprintf(buf + vn, sizeof buf - vn, " \xc2\xb7 %s", ct);
                } else if (has_cost && cost > 0.0 && vn < sizeof buf) {
                    vn += (size_t)snprintf(buf + vn, sizeof buf - vn, " \xc2\xb7 $%.3f", cost);
                }
            }
            row->value = strdup(buf);
            row->valid = !(is_perm || is_fail);
            if (is_perm && c_ptitle[0]) {
                char ct[260];
                ag_sanitize_1line(c_ptitle, ct, sizeof ct, 220);
                (void)snprintf(buf, sizeof buf, "Permission needed: %s", ct);
            } else if (is_fail && c_emsg[0]) {
                char ct[260];
                ag_sanitize_1line(c_emsg, ct, sizeof ct, 220);
                (void)snprintf(buf, sizeof buf, "Error: %s", ct);
            } else if (c_title[0] && c_prev[0]) {
                char ct[128], cp[260];
                ag_sanitize_1line(c_title, ct, sizeof ct, 80);
                ag_sanitize_1line(c_prev, cp, sizeof cp, 160);
                (void)snprintf(buf, sizeof buf, "%s \xc2\xb7 %s", ct, cp);
            } else if (c_prev[0]) {
                ag_sanitize_1line(c_prev, buf, sizeof buf, 240);
            } else if (c_title[0]) {
                ag_sanitize_1line(c_title, buf, sizeof buf, 220);
            } else if (c_tools[0]) {
                char ct[260];
                ag_sanitize_1line(c_tools, ct, sizeof ct, 220);
                (void)snprintf(buf, sizeof buf, "tools: %s", ct);
            } else {
                (void)snprintf(buf, sizeof buf, "(waiting for output)");
            }
            row->description = strdup(buf);
            {
                size_t an = (size_t)snprintf(buf, sizeof buf, "harness: %s \xc2\xb7 %s", c_har[0] ? c_har : "pic", c_pm);
                if (tcnt > 0 && an < sizeof buf) {
                    an += (size_t)snprintf(buf + an, sizeof buf - an, " \xc2\xb7 %d tool%s", tcnt, tcnt == 1 ? "" : "s");
                }
                if (csize > 0 && cused > 0 && an < sizeof buf) {
                    char csz[24];
                    tui_fmt_tokens(csize, csz, sizeof csz);
                    an += (size_t)snprintf(buf + an, sizeof buf - an, " \xc2\xb7 %.1f%%/%s",
                                           100.0 * (double)cused / (double)csize, csz);
                }
                if (has_cost && cost > 0.0 && an < sizeof buf) {
                    (void)snprintf(buf + an, sizeof buf - an, " \xc2\xb7 $%.4f", cost);
                }
                row->applies = strdup(buf);
            }
            total++;
            running += is_run;
            perm += is_perm;

            /* Indented rows for mirrored ACP subagent_update descendants. */
            if (desc && *desc == '[' && strcmp(desc, "[]") != 0) {
                sqlite3_stmt *dq = NULL;
                size_t di = 0;
                if (sqlite3_prepare_v2(
                        cl_db,
                        "SELECT coalesce(json_extract(value,'$.childSessionId'),''),"
                        " coalesce(json_extract(value,'$.state'),''), coalesce(json_extract(value,'$.title'),''),"
                        " coalesce(json_extract(value,'$.costUsd'),0.0), json_type(value,'$.costUsd') IS NOT NULL"
                        " FROM json_each(?1)",
                        -1, &dq, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(dq, 1, desc, -1, SQLITE_STATIC);
                    while (sqlite3_step(dq) == SQLITE_ROW) {
                        const char *cid = (const char *)sqlite3_column_text(dq, 0);
                        const char *cst = (const char *)sqlite3_column_text(dq, 1);
                        const char *ctitle = (const char *)sqlite3_column_text(dq, 2);
                        double ccost = sqlite3_column_double(dq, 3);
                        int chas = sqlite3_column_int(dq, 4);
                        char c_cid[64], c_cst[32], c_ctitle[128];
                        tui_setting *drow = NULL;
                        if (!cid || !*cid || ag_append_row(a, &cap, &drow) != 0) {
                            break;
                        }
                        ag_sanitize_impl(cid, c_cid, sizeof c_cid, sizeof c_cid - 1, 0);
                        ag_sanitize_impl(cst ? cst : "", c_cst, sizeof c_cst, sizeof c_cst - 1, 0);
                        ag_sanitize_impl(ctitle ? ctitle : "", c_ctitle, sizeof c_ctitle, sizeof c_ctitle - 1, 0);
                        (void)snprintf(buf, sizeof buf, "d:%.24s:%zu", id, di++);
                        drow->id = strdup(buf);
                        drow->key = strdup(c_cst);
                        drow->kind = strdup("info");
                        drow->def = strdup("");
                        drow->def_label = strdup("desc");
                        drow->group = strdup(is_perm ? "Needs permission" : is_run ? "Running" : is_idle ? "Idle" : "Completed");
                        (void)snprintf(buf, sizeof buf, "  `- %.24s %.36s", c_cid, c_ctitle);
                        drow->name = strdup(buf);
                        if (chas) {
                            (void)snprintf(buf, sizeof buf, "%s \xc2\xb7 $%.4f", c_cst, ccost);
                        } else {
                            (void)snprintf(buf, sizeof buf, "%s", c_cst);
                        }
                        drow->value = strdup(buf);
                        drow->valid = 1;
                        (void)snprintf(buf, sizeof buf, "Mirrored descendant of %s (%s)", id, c_cid);
                        drow->description = strdup(buf);
                        drow->applies = strdup("mirrored ACP descendant (select parent row to steer or stop)");
                    }
                }
                sqlite3_finalize(dq);
            }
        }
    }
    sqlite3_finalize(q);
    free(data);
    if (total == 0) {
        tui_setting *row = NULL;
        if (ag_append_row(a, &cap, &row) == 0) {
            row->id = strdup("none");
            row->key = strdup("");
            row->kind = strdup("info");
            row->def = strdup("");
            row->def_label = strdup("empty");
            row->group = strdup("");
            row->name = strdup("No subagents yet");
            row->value = strdup("");
            row->valid = 1;
            row->description = strdup("Subagents spawned via the agent tool appear here with live output and controls.");
            row->applies = strdup("r: refresh \xc2\xb7 esc: close");
        }
    }
    (void)snprintf(a->ag.head, sizeof a->ag.head, "%d subagent%s \xc2\xb7 %d running%s%s", total,
                   total == 1 ? "" : "s", running, perm ? " \xc2\xb7 " : "",
                   perm ? "permission waiting" : "");
}

static void ag_close(app *a) {
    a->ag.on = 0;
    a->ag.steer_id[0] = '\0';
    a->ag.steer_buf[0] = '\0';
    a->ag.steer_len = 0;
    a->ag.steer_queue = 0;
    tui_settings_free(&a->ag.l);
}

static void ag_open(app *a) {
    memset(&a->ag.p, 0, sizeof a->ag.p);
    a->ag.p.title = "Subagents";
    a->ag.p.head = a->ag.head;
    a->ag.p.hint = ag_hint;
    a->ag.steer_id[0] = '\0';
    a->ag.steer_buf[0] = '\0';
    a->ag.steer_len = 0;
    a->ag.steer_queue = 0;
    a->ag.on = 1;
    ag_build(a);
}

static void ag_inspect_one(app *a, const char *id, int in_panel) {
    char err[PIC_ERR_CAP] = "";
    char *m = cl_member("subagentId", id);
    char *data = m ? cl_ask("inspect_subagent", m, err, sizeof err) : NULL;
    free(m);
    if (!data) {
        if (in_panel) {
            ag_note(a, 1, "%s%s", err[0] ? err : "cannot inspect subagent", "");
        } else {
            notice(a, RED, "%s", err[0] ? err : "cannot inspect subagent");
        }
        return;
    }
    {
        char *har = cl_get(data, "$.subagent.harness");
        char *st = cl_get(data, "$.subagent.state");
        char *out = cl_get(data, "$.subagent.output");
        char *tools = cl_get(data, "$.subagent.toolSummary");
        char *ptitle = cl_get(data, "$.subagent.pendingPermission.title");
        char c_har[64], c_st[32], c_tools[512], c_ptitle[256];
        char *c_out = out ? ag_sanitize_ml_alloc(out) : NULL;
        ag_sanitize_impl(har ? har : "pic", c_har, sizeof c_har, sizeof c_har - 1, 0);
        ag_sanitize_impl(st ? st : "", c_st, sizeof c_st, sizeof c_st - 1, 0);
        ag_sanitize_impl(tools ? tools : "", c_tools, sizeof c_tools, sizeof c_tools - 1, 0);
        ag_sanitize_impl(ptitle ? ptitle : "", c_ptitle, sizeof c_ptitle, sizeof c_ptitle - 1, 0);
        notice(a, DIM, "subagent %s [%s] (%s)%s%s%s%s\n%s", id, c_har[0] ? c_har : "pic", c_st,
               c_ptitle[0] ? " | PERM: " : "", c_ptitle, c_tools[0] ? " | tools: " : "", c_tools,
               c_out && *c_out ? c_out : "(no output yet)");
        if (in_panel) {
            ag_note(a, 0, "Inspected %s (%s) — details shown in transcript.", id, c_st);
        }
        free(c_out);
        free(har);
        free(st);
        free(out);
        free(tools);
        free(ptitle);
    }
    free(data);
}

static void ag_send_steer(app *a, const char *id, const char *msg, int queue, int in_panel) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data;
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, id);
    sqlite3_str_appendall(t, ",\"message\":");
    cl_quote_to(t, msg);
    sqlite3_str_appendall(t, queue ? ",\"delivery\":\"queue\"" : ",\"delivery\":\"interrupt\"");
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("steer_subagent", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        if (in_panel) {
            ag_note(a, 1, "%s%s", err[0] ? err : "cannot steer subagent", "");
        } else {
            notice(a, RED, "%s", err[0] ? err : "cannot steer subagent");
        }
    } else {
        if (in_panel) {
            ag_note(a, 0, "%s %s.", queue ? "Queued message for" : "Steered", id);
        } else {
            notice(a, DIM, "%s subagent %s", queue ? "queued message for" : "steered", id);
        }
    }
    free(data);
}

static void ag_send_stop(app *a, const char *id, const char *action, int in_panel) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data;
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, id);
    sqlite3_str_appendall(t, ",\"action\":");
    cl_quote_to(t, action);
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("stop_subagent", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        if (in_panel) {
            ag_note(a, 1, "%s%s", err[0] ? err : "cannot stop subagent", "");
        } else {
            notice(a, RED, "%s", err[0] ? err : "cannot stop subagent");
        }
    } else {
        if (in_panel) {
            ag_note(a, 0, "%s %s.", strcmp(action, "cancel") == 0 ? "Cancelled" : "Terminated", id);
        } else {
            notice(a, DIM, "%s subagent %s", strcmp(action, "cancel") == 0 ? "cancelled" : "terminated", id);
        }
    }
    free(data);
}

static void ag_send_perm(app *a, const char *id, const char *decision, int in_panel) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data;
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, id);
    sqlite3_str_appendall(t, ",\"decision\":");
    cl_quote_to(t, decision);
    sqlite3_str_appendall(t, ",\"by\":\"terminal\"");
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("decide_subagent_permission", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        if (in_panel) {
            ag_note(a, 1, "%s%s", err[0] ? err : "cannot decide permission", "");
        } else {
            notice(a, RED, "%s", err[0] ? err : "cannot decide permission");
        }
    } else {
        if (in_panel) {
            ag_note(a, 0, "Permission '%s' sent to %s.", decision, id);
        } else {
            notice(a, DIM, "permission '%s' sent to subagent %s", decision, id);
        }
    }
    free(data);
}

static size_t ag_scan_tok(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    size_t n = 0;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    while (*p && *p != ' ' && *p != '\t') {
        if (n + 1 < cap) {
            out[n++] = *p;
        }
        p++;
    }
    if (cap) {
        out[n] = '\0';
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    *pp = p;
    return n;
}

static void ag_command(app *a, const char *arg) {
    const char *p = arg ? arg : "";
    char sub[24] = "", id[64] = "", flag[64] = "";
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (!*p) {
        ag_open(a);
        return;
    }
    ag_scan_tok(&p, sub, sizeof sub);
    if (strcmp(sub, "inspect") == 0) {
        if (ag_scan_tok(&p, id, sizeof id) > 0 && !*p) {
            ag_inspect_one(a, id, 0);
            return;
        }
    } else if (strcmp(sub, "steer") == 0) {
        if (ag_scan_tok(&p, id, sizeof id) > 0 && *p) {
            int queue = 0;
            const char *saved = p;
            if (ag_scan_tok(&p, flag, sizeof flag) > 0) {
                if (strcmp(flag, "--queue") == 0) {
                    queue = 1;
                } else if (strcmp(flag, "--interrupt") == 0) {
                    queue = 0;
                } else {
                    p = saved;
                }
            }
            size_t mlen = strlen(p);
            while (mlen > 0 && (p[mlen - 1] == ' ' || p[mlen - 1] == '\t')) {
                mlen--;
            }
            if (mlen > 0) {
                char *msg = malloc(mlen + 1);
                if (msg) {
                    memcpy(msg, p, mlen);
                    msg[mlen] = '\0';
                    ag_send_steer(a, id, msg, queue, 0);
                    free(msg);
                    return;
                }
            }
        }
    } else if (strcmp(sub, "stop") == 0) {
        if (ag_scan_tok(&p, id, sizeof id) > 0) {
            int cancel = 0;
            if (*p) {
                ag_scan_tok(&p, flag, sizeof flag);
                if (strcmp(flag, "--cancel") != 0 || *p) {
                    notice(a, RED, "unknown argument '%s' — usage: /agents stop ID [--cancel]", flag);
                    return;
                }
                cancel = 1;
            }
            ag_send_stop(a, id, cancel ? "cancel" : "terminate", 0);
            return;
        }
    } else if (strcmp(sub, "allow") == 0) {
        if (ag_scan_tok(&p, id, sizeof id) > 0) {
            int always = 0;
            if (*p) {
                ag_scan_tok(&p, flag, sizeof flag);
                if (strcmp(flag, "--always") != 0 || *p) {
                    notice(a, RED, "unknown argument '%s' — usage: /agents allow ID [--always]", flag);
                    return;
                }
                always = 1;
            }
            ag_send_perm(a, id, always ? "allow_always" : "allow", 0);
            return;
        }
    } else if (strcmp(sub, "deny") == 0) {
        if (ag_scan_tok(&p, id, sizeof id) > 0 && !*p) {
            ag_send_perm(a, id, "deny", 0);
            return;
        }
    }
    notice(a, DIM,
           "usage: /agents [inspect ID | steer ID [--queue|--interrupt] MSG | stop ID [--cancel] | allow ID [--always] | deny ID]");
}

static void ag_key(app *a, const tui_key *k) {
    tui_panel_act act;
    char c = k->kind == TUI_KEY_CHAR && k->text[1] == '\0' ? k->text[0] : 0;
    a->esc_at = 0;
    a->ctrl_c_at = 0;

    /* Inline steer / queue input mode */
    if (a->ag.steer_id[0]) {
        if (k->kind == TUI_KEY_ESC || k->kind == TUI_KEY_CTRL_C) {
            a->ag.steer_id[0] = '\0';
            a->ag.steer_buf[0] = '\0';
            a->ag.steer_len = 0;
            a->ag.steer_queue = 0;
            a->ag.p.note[0] = '\0';
            return;
        }
        if (k->kind == TUI_KEY_ENTER) {
            char sid[64], msg[512];
            int queue = a->ag.steer_queue;
            (void)snprintf(sid, sizeof sid, "%s", a->ag.steer_id);
            (void)snprintf(msg, sizeof msg, "%s", a->ag.steer_buf);
            a->ag.steer_id[0] = '\0';
            a->ag.steer_buf[0] = '\0';
            a->ag.steer_len = 0;
            a->ag.steer_queue = 0;
            if (msg[0]) {
                ag_send_steer(a, sid, msg, queue, 1);
                ag_build(a);
            } else {
                a->ag.p.note[0] = '\0';
            }
            return;
        }
        if (k->kind == TUI_KEY_BACKSPACE) {
            while (a->ag.steer_len > 0) {
                unsigned char b = (unsigned char)a->ag.steer_buf[--a->ag.steer_len];
                if ((b & 0xc0) != 0x80) {
                    break;
                }
            }
            a->ag.steer_buf[a->ag.steer_len] = '\0';
        } else if (k->kind == TUI_KEY_CHAR && k->text[0]) {
            size_t n = strlen(k->text);
            if (a->ag.steer_len + n + 1 < sizeof a->ag.steer_buf) {
                memcpy(a->ag.steer_buf + a->ag.steer_len, k->text, n);
                a->ag.steer_len += n;
                a->ag.steer_buf[a->ag.steer_len] = '\0';
            }
        }
        (void)snprintf(a->ag.p.note, sizeof a->ag.p.note, "%s %s> %s_", a->ag.steer_queue ? "queue" : "steer",
                       a->ag.steer_id, a->ag.steer_buf);
        a->ag.p.note_err = 0;
        return;
    }

    if (k->kind == TUI_KEY_MOUSE) {
        int line, col, hit = tui_render_hit(a->r, k->mx, k->my, &line, &col);
        if (hit == TUI_HIT_VIEW) {
            return;
        }
        if (k->mouse == TUI_MOUSE_WHEEL) {
            tui_key step = {.kind = k->button < 0 ? TUI_KEY_UP : TUI_KEY_DOWN};
            (void)tui_panel_key(&a->ag.p, &a->ag.l, &step, &act);
        } else if (k->mouse == TUI_MOUSE_PRESS && k->button == 0 && line >= 0) {
            (void)tui_panel_click(&a->ag.p, &a->ag.l, (size_t)line);
        }
        return;
    }

    a->ag.p.note[0] = '\0';
    switch (k->kind) {
    case TUI_KEY_UP:
    case TUI_KEY_DOWN:
    case TUI_KEY_PAGEUP:
    case TUI_KEY_PAGEDOWN:
    case TUI_KEY_HOME:
    case TUI_KEY_END:
    case TUI_KEY_CTRL_HOME:
    case TUI_KEY_CTRL_END: (void)tui_panel_key(&a->ag.p, &a->ag.l, k, &act); return;
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C: ag_close(a); return;
    case TUI_KEY_ENTER: {
        const tui_setting *row = tui_settings_get(&a->ag.l, a->ag.p.sel);
        if (row && row->def_label && strcmp(row->def_label, "subagent") == 0) {
            char sid[65];
            (void)snprintf(sid, sizeof sid, "%s", row->id);
            (void)portal_open(a, sid, 1);
        }
        return;
    }
    default: break;
    }

    if (c == 'r') {
        ag_build(a);
        ag_note(a, 0, "Refreshed subagent list.%s", "", "");
        return;
    }
    {
        const tui_setting *row = tui_settings_get(&a->ag.l, a->ag.p.sel);
        if (!row || !row->def_label || strcmp(row->def_label, "subagent") != 0) {
            return;
        }
        if (c == 's' || c == 'q') {
            (void)snprintf(a->ag.steer_id, sizeof a->ag.steer_id, "%s", row->id);
            a->ag.steer_buf[0] = '\0';
            a->ag.steer_len = 0;
            a->ag.steer_queue = (c == 'q');
            ag_note(a, 0, "%s %s> _ (enter sends, esc cancels)", a->ag.steer_queue ? "queue" : "steer",
                    a->ag.steer_id);
        } else if (c == 'x') {
            int running = row->key && (strcmp(row->key, "running") == 0 || strcmp(row->key, "requires_action") == 0);
            char id[65];
            (void)snprintf(id, sizeof id, "%s", row->id);
            ag_send_stop(a, id, running ? "cancel" : "terminate", 1);
            ag_drain_push(a);
            ag_build(a);
        } else if (c == 'X') {
            char id[65];
            (void)snprintf(id, sizeof id, "%s", row->id);
            ag_send_stop(a, id, "terminate", 1);
            ag_drain_push(a);
            ag_build(a);
        } else if (c == 'a' || c == 'A' || c == 'd') {
            char id[65];
            (void)snprintf(id, sizeof id, "%s", row->id);
            ag_send_perm(a, id, c == 'a' ? "allow" : c == 'A' ? "allow_always" : "deny", 1);
            ag_drain_push(a);
            ag_build(a);
        }
    }
}

static void ag_push_cb(void *ctx, const char *json) {
    app *a = ctx;
    if (a && json && *json) {
        on_event(a, json);
    }
}

static void ag_drain_push(app *a) {
    if (a && a->o && a->o->drain_events) {
        a->o->drain_events(ag_push_cb, a);
    }
}

static void ag_to_command(app *a, const char *arg) {
    const char *p = arg ? arg : "";
    char id[65] = "", flag[32] = "";
    int queue = 1;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (ag_scan_tok(&p, id, sizeof id) == 0 || !*p) {
        notice(a, DIM, "usage: /to SLUG [--interrupt|--queue] MSG");
        return;
    }
    {
        const char *saved = p;
        if (ag_scan_tok(&p, flag, sizeof flag) > 0) {
            if (strcmp(flag, "--interrupt") == 0) {
                queue = 0;
            } else if (strcmp(flag, "--queue") == 0) {
                queue = 1;
            } else {
                p = saved;
            }
        }
    }
    {
        size_t mlen = strlen(p);
        while (mlen > 0 && (p[mlen - 1] == ' ' || p[mlen - 1] == '\t')) {
            mlen--;
        }
        if (mlen == 0) {
            notice(a, DIM, "usage: /to SLUG [--interrupt|--queue] MSG");
            return;
        }
        char *msg = malloc(mlen + 1);
        if (msg) {
            memcpy(msg, p, mlen);
            msg[mlen] = '\0';
            ag_send_steer(a, id, msg, queue, 0);
            ag_drain_push(a);
            free(msg);
        }
    }
}

/* ---- Interactive Portal Mode ---------------------------------------------------------------- */

static void pt_qfree(app *a) {
    for (int i = 0; i < a->pt.nqueued; i++) {
        free(a->pt.queued[i]);
        a->pt.queued[i] = NULL;
    }
    a->pt.nqueued = 0;
}

static void pt_commit_lines(app *a, tui_lines *l) {
    if (a->pt.tr) {
        (void)tui_transcript_lines(a->pt.tr, (const char *const *)l->lines, l->n);
    }
    if (a->pt.on) {
        (void)tui_render_commit(a->r, (const char *const *)l->lines, l->n);
    }
    if (l->n) {
        a->pt.last_blank = !*l->lines[l->n - 1];
    }
    tui_lines_clear(l);
}

static void pt_commit_drawn(app *a, tui_lines *l) {
    if (a->pt.on) {
        (void)tui_render_commit(a->r, (const char *const *)l->lines, l->n);
    }
    if (l->n) {
        a->pt.last_blank = !*l->lines[l->n - 1];
    }
    tui_lines_clear(l);
}

static void pt_commit_text(app *a, const char *prefix, const char *s) {
    tui_lines l = {NULL, 0, 0}, out = {NULL, 0, 0};
    size_t cols = transcript_cols(a);
    if (tui_wrap(s, strlen(s), cols, &l) != 0) {
        return;
    }
    for (size_t i = 0; i < l.n; i++) {
        app_text t = {NULL, 0, 0};
        (void)text_add(&t, prefix, strlen(prefix));
        (void)text_add(&t, l.lines[i], strlen(l.lines[i]));
        if (*prefix) {
            (void)text_add(&t, RESET, strlen(RESET));
        }
        (void)tui_lines_add(&out, t.buf ? t.buf : "", t.len);
        free(t.buf);
    }
    tui_lines_clear(&l);
    pt_commit_lines(a, &out);
}

static void pt_notice(app *a, const char *style, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pt_commit_text(a, style, buf);
}

static void pt_commit_user(app *a, const char *msg) {
    tui_lines l = {NULL, 0, 0};
    if (!a->pt.last_blank) {
        (void)tui_lines_add(&l, "", 0);
    }
    (void)tui_user_message_lines(msg ? msg : "", transcript_cols(a), a->links, &l);
    (void)tui_lines_add(&l, "", 0);
    pt_commit_lines(a, &l);
}

static void pt_commit_md(app *a, const char *md) {
    tui_lines l = {NULL, 0, 0};
    tui_md_opts o;
    if (!md || !*md) {
        return;
    }
    md_opts(a, &o);
    (void)tui_markdown(md, strlen(md), transcript_cols(a), &o, &l);
    if (l.n) {
        (void)tui_lines_add(&l, "", 0);
        pt_commit_lines(a, &l);
    }
    tui_lines_clear(&l);
}

static void pt_commit_thinking(app *a, const char *txt) {
    if (!txt || !txt[strspn(txt, " \t\r\n")]) {
        return;
    }
    tui_lines l = {NULL, 0, 0};
    if (!a->pt.last_blank) {
        (void)tui_lines_add(&l, "", 0);
        pt_commit_lines(a, &l);
    }
    if (a->pt.tr) {
        (void)tui_transcript_thinking(a->pt.tr, txt);
    }
    (void)tui_thinking_lines(txt, a->hide_thinking, transcript_cols(a), &l);
    pt_commit_drawn(a, &l);
    (void)tui_lines_add(&l, "", 0);
    pt_commit_lines(a, &l);
}

static void pt_commit_tool(app *a, const char *label, int state) {
    tui_lines l = {NULL, 0, 0};
    tui_tool t = {label && *label ? label : "tool", "", NULL, "", state, -1, NULL, NULL};
    if (a->pt.tr) {
        (void)tui_transcript_tool(a->pt.tr, &t);
    }
    (void)tui_tool_lines(&t, a->expand_tools, transcript_cols(a), &l);
    pt_commit_drawn(a, &l);
}

static void pt_flush_live(app *a) {
    if (a->pt.thinking.len) {
        pt_commit_thinking(a, a->pt.thinking.buf);
        text_clear(&a->pt.thinking);
    }
    if (a->pt.stream.len) {
        free(a->last_reply);
        a->last_reply = strdup(a->pt.stream.buf);
        pt_commit_md(a, a->pt.stream.buf);
        text_clear(&a->pt.stream);
    }
}

static void pt_header_line(const app *a, char *out, size_t cap) {
    char badge[32], ws_raw[256], ws_short[256];
    const char *ws = a->o && a->o->workspace && a->o->workspace[0] ? a->o->workspace : ".";
    const char *home = getenv("HOME");
    size_t hl = home ? strlen(home) : 0;
    int under = hl > 0 && strncmp(ws, home, hl) == 0 && (ws[hl] == '/' || !ws[hl]);
    (void)snprintf(ws_raw, sizeof ws_raw, "%s%s", under ? "~" : "", under ? ws + hl : ws);
    ag_sanitize_impl(ws_raw, ws_short, sizeof ws_short, sizeof ws_short - 1, 0);
    ag_kind_badge(a->pt.kind, a->pt.transport, a->pt.context_mode, badge, sizeof badge);
    if (a->pt.model[0] && a->pt.effort[0]) {
        (void)snprintf(out, cap, "\xe2\xac\xa1 %s \xc2\xb7 %s (%s) \xc2\xb7 %s (%s) \xc2\xb7 %s",
                       a->pt.harness[0] ? a->pt.harness : "pic", a->pt.model, a->pt.effort, badge,
                       a->pt.perm_mode[0] ? a->pt.perm_mode : "allow", ws_short);
    } else if (a->pt.model[0]) {
        (void)snprintf(out, cap, "\xe2\xac\xa1 %s \xc2\xb7 %s \xc2\xb7 %s (%s) \xc2\xb7 %s",
                       a->pt.harness[0] ? a->pt.harness : "pic", a->pt.model, badge,
                       a->pt.perm_mode[0] ? a->pt.perm_mode : "allow", ws_short);
    } else {
        (void)snprintf(out, cap, "\xe2\xac\xa1 %s \xc2\xb7 %s (%s) \xc2\xb7 %s",
                       a->pt.harness[0] ? a->pt.harness : "pic", badge,
                       a->pt.perm_mode[0] ? a->pt.perm_mode : "allow", ws_short);
    }
}

static void pt_hydrate(app *a, const char *data) {
    char *id = cl_get(data, "$.subagent.id"), *kind = cl_get(data, "$.subagent.kind"),
         *har = cl_get(data, "$.subagent.harness"), *trans = cl_get(data, "$.subagent.transport"),
         *ctxm = cl_get(data, "$.subagent.contextMode"), *pmode = cl_get(data, "$.subagent.permissionMode"),
         *mdl = cl_get(data, "$.subagent.model"), *eff = cl_get(data, "$.subagent.thinking"),
         *avm = cl_get(data, "$.subagent.availableModels"), *ave = cl_get(data, "$.subagent.availableEfforts"),
         *title = cl_get(data, "$.subagent.title"), *st = cl_get(data, "$.subagent.state"),
         *atool = cl_get(data, "$.subagent.activeTool"), *ptitle = cl_get(data, "$.subagent.pendingPermission.title"),
         *emsg = cl_get(data, "$.subagent.error"), *out_txt = cl_get(data, "$.subagent.output"),
         *cost_s = cl_get(data, "$.subagent.costUsd");
    char *tc_s = cl_get(data, "$.subagent.toolCount"), *hc_s = cl_get(data, "$.subagent.hasCost"),
         *cu_s = cl_get(data, "$.subagent.contextUsed"), *cs_s = cl_get(data, "$.subagent.contextSize"),
         *sm_s = cl_get(data, "$.subagent.startedMs"), *qw_s = cl_get(data, "$.subagent.quotaWindows"),
         *lv_s = cl_get(data, "$.subagent.live"), *res_s = cl_get(data, "$.subagent.resumable");
    char hdr[512];
    int tx_count = 0;

    ag_sanitize_impl(id ? id : "", a->pt.id, sizeof a->pt.id, sizeof a->pt.id - 1, 0);
    ag_sanitize_impl(kind ? kind : "subagent", a->pt.kind, sizeof a->pt.kind, sizeof a->pt.kind - 1, 0);
    ag_sanitize_impl(har ? har : "pic", a->pt.harness, sizeof a->pt.harness, sizeof a->pt.harness - 1, 0);
    ag_sanitize_impl(trans ? trans : "stdio", a->pt.transport, sizeof a->pt.transport, sizeof a->pt.transport - 1, 0);
    ag_sanitize_impl(ctxm ? ctxm : "fresh", a->pt.context_mode, sizeof a->pt.context_mode, sizeof a->pt.context_mode - 1, 0);
    ag_sanitize_impl(pmode ? pmode : "read-only", a->pt.perm_mode, sizeof a->pt.perm_mode, sizeof a->pt.perm_mode - 1, 0);
    ag_sanitize_impl(mdl ? mdl : "", a->pt.model, sizeof a->pt.model, sizeof a->pt.model - 1, 0);
    ag_sanitize_impl(eff ? eff : "", a->pt.effort, sizeof a->pt.effort, sizeof a->pt.effort - 1, 0);
    ag_sanitize_impl(avm ? avm : "", a->pt.available_models, sizeof a->pt.available_models,
                     sizeof a->pt.available_models - 1, 0);
    ag_sanitize_impl(ave ? ave : "", a->pt.available_efforts, sizeof a->pt.available_efforts,
                     sizeof a->pt.available_efforts - 1, 0);
    ag_sanitize_impl(title ? title : "", a->pt.title, sizeof a->pt.title, sizeof a->pt.title - 1, 0);
    ag_sanitize_impl(st ? st : "idle", a->pt.state, sizeof a->pt.state, sizeof a->pt.state - 1, 0);
    ag_sanitize_impl(atool ? atool : "", a->pt.active_tool, sizeof a->pt.active_tool, sizeof a->pt.active_tool - 1, 0);
    ag_sanitize_impl(ptitle ? ptitle : "", a->pt.perm_title, sizeof a->pt.perm_title, sizeof a->pt.perm_title - 1, 0);
    ag_sanitize_impl(emsg ? emsg : "", a->pt.error, sizeof a->pt.error, sizeof a->pt.error - 1, 0);
    a->pt.tool_count = tc_s ? atoi(tc_s) : 0;
    a->pt.has_cost = hc_s && (strcmp(hc_s, "1") == 0 || strcmp(hc_s, "true") == 0);
    a->pt.cost_usd = cost_s ? strtod(cost_s, NULL) : 0.0;
    a->pt.ctx_used = cu_s ? strtoll(cu_s, NULL, 10) : 0;
    a->pt.ctx_size = cs_s ? strtoll(cs_s, NULL, 10) : 0;
    a->pt.quota_json[0] = '\0';
    if (qw_s && qw_s[0] == '[' && strcmp(qw_s, "[]") != 0) {
        (void)snprintf(a->pt.quota_json, sizeof a->pt.quota_json, "%s", qw_s);
    }
    a->pt.started_ms = sm_s ? strtoll(sm_s, NULL, 10) : 0;
    a->pt.live = lv_s && (strcmp(lv_s, "1") == 0 || strcmp(lv_s, "true") == 0);
    a->pt.resumable = res_s && (strcmp(res_s, "1") == 0 || strcmp(res_s, "true") == 0);

    if (!a->pt.tr) {
        a->pt.tr = tui_transcript_new();
        sync_image_opts(a);
    } else {
        tui_transcript_clear(a->pt.tr);
        sync_image_opts(a);
    }
    text_clear(&a->pt.stream);
    text_clear(&a->pt.thinking);
    a->pt.live_tool_on = 0;
    a->pt.live_tool_title[0] = '\0';
    a->pt.live_tool_status[0] = '\0';
    pt_qfree(a);
    a->pt.last_blank = 1;

    /* Hydrate with a->pt.on = 0 so everything is rendered in one single flicker-free replace. */
    a->pt.on = 0;
    pt_header_line(a, hdr, sizeof hdr);
    pt_commit_text(a, CYAN, hdr);
    {
        tui_lines sp = {NULL, 0, 0};
        (void)tui_lines_add(&sp, "", 0);
        pt_commit_lines(a, &sp);
    }

    if (cl_db) {
        sqlite3_stmt *q = NULL;
        if (sqlite3_prepare_v2(
                cl_db,
                "SELECT coalesce(json_extract(value,'$.kind'),''), coalesce(json_extract(value,'$.text'),''),"
                " coalesce(json_extract(value,'$.title'),''), coalesce(json_extract(value,'$.status'),''),"
                " coalesce(json_extract(value,'$.state'),'')"
                " FROM json_each(?1, '$.subagent.transcript')",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *ik = (const char *)sqlite3_column_text(q, 0);
                const char *itxt = (const char *)sqlite3_column_text(q, 1);
                const char *ititle = (const char *)sqlite3_column_text(q, 2);
                const char *istatus = (const char *)sqlite3_column_text(q, 3);
                const char *istate = (const char *)sqlite3_column_text(q, 4);
                tx_count++;
                if (!ik) {
                    continue;
                }
                if (strcmp(ik, "user") == 0) {
                    char *clean = ag_sanitize_ml_alloc(itxt ? itxt : "");
                    pt_commit_user(a, clean ? clean : "");
                    free(clean);
                } else if (strcmp(ik, "thought") == 0) {
                    char *clean = ag_sanitize_ml_alloc(itxt ? itxt : "");
                    pt_commit_thinking(a, clean ? clean : "");
                    free(clean);
                } else if (strcmp(ik, "assistant") == 0) {
                    char *clean = ag_sanitize_ml_alloc(itxt ? itxt : "");
                    if (clean && *clean) {
                        free(a->last_reply);
                        a->last_reply = strdup(clean);
                        pt_commit_md(a, clean);
                    }
                    free(clean);
                } else if (strcmp(ik, "tool") == 0) {
                    char clab[180];
                    int tst = (istatus && (strcmp(istatus, "failed") == 0 || strcmp(istatus, "cancelled") == 0))
                                  ? TUI_TOOL_ERROR
                                  : (istatus && strcmp(istatus, "completed") == 0) ? TUI_TOOL_OK
                                                                                    : TUI_TOOL_PENDING;
                    ag_sanitize_impl(ititle ? ititle : "tool", clab, sizeof clab, sizeof clab - 1, 0);
                    if (tst == TUI_TOOL_PENDING && strcmp(a->pt.state, "running") == 0) {
                        a->pt.live_tool_on = 1;
                        (void)snprintf(a->pt.live_tool_title, sizeof a->pt.live_tool_title, "%s", clab);
                    } else {
                        pt_commit_tool(a, clab, tst == TUI_TOOL_PENDING ? TUI_TOOL_OK : tst);
                    }
                } else if (strcmp(ik, "permission") == 0) {
                    char clab[256], cst[32];
                    ag_sanitize_impl(ititle ? ititle : "permission", clab, sizeof clab, sizeof clab - 1, 0);
                    ag_sanitize_impl(istate ? istate : "pending", cst, sizeof cst, sizeof cst - 1, 0);
                    pt_notice(a, strcmp(cst, "denied") == 0 ? RED : strcmp(cst, "allowed") == 0 ? GREEN : YELLOW,
                              "\xe2\x9a\xa0 Permission: %s (%s)", clab, cst);
                } else if (strcmp(ik, "error") == 0) {
                    char *clean = ag_sanitize_ml_alloc(itxt ? itxt : "");
                    pt_notice(a, RED, "Error: %s", clean ? clean : "");
                    free(clean);
                }
            }
        }
        sqlite3_finalize(q);

        /* Mirrored ACP descendants, if any. */
        if (sqlite3_prepare_v2(
                cl_db,
                "SELECT coalesce(json_extract(value,'$.childSessionId'),''),"
                " coalesce(json_extract(value,'$.state'),''), coalesce(json_extract(value,'$.title'),'')"
                " FROM json_each(?1, '$.subagent.descendants')",
                -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_text(q, 1, data, -1, SQLITE_STATIC);
            while (sqlite3_step(q) == SQLITE_ROW) {
                const char *cid = (const char *)sqlite3_column_text(q, 0);
                const char *cst = (const char *)sqlite3_column_text(q, 1);
                const char *ct = (const char *)sqlite3_column_text(q, 2);
                char ccid[64], ccst[32], cct[128];
                if (!cid || !*cid) {
                    continue;
                }
                ag_sanitize_impl(cid, ccid, sizeof ccid, sizeof ccid - 1, 0);
                ag_sanitize_impl(cst ? cst : "", ccst, sizeof ccst, sizeof ccst - 1, 0);
                ag_sanitize_impl(ct ? ct : "", cct, sizeof cct, sizeof cct - 1, 0);
                pt_notice(a, DIM, "  \xe2\x86\xb3 child %s (%s)%s%s", ccid, ccst, cct[0] ? " \xc2\xb7 " : "", cct);
            }
        }
        sqlite3_finalize(q);
    }

    if (tx_count == 0 && out_txt && *out_txt) {
        char *clean = ag_sanitize_ml_alloc(out_txt);
        if (clean && *clean) {
            pt_commit_md(a, clean);
        }
        free(clean);
    }
    if (a->pt.error[0] && strcmp(a->pt.state, "failed") == 0 && tx_count == 0) {
        pt_notice(a, RED, "Error: %s", a->pt.error);
    }

    free(id);
    free(kind);
    free(har);
    free(trans);
    free(ctxm);
    free(pmode);
    free(mdl);
    free(eff);
    free(avm);
    free(ave);
    free(title);
    free(st);
    free(atool);
    free(ptitle);
    free(emsg);
    free(out_txt);
    free(cost_s);
    free(tc_s);
    free(hc_s);
    free(cu_s);
    free(cs_s);
    free(sm_s);
    free(qw_s);
    free(lv_s);
    free(res_s);
}

static void portal_enter_data(app *a, const char *data, int standalone) {
    if (!a->pt.on) {
        const char *draft = tui_editor_text(a->ed);
        free(a->pt.saved_draft);
        a->pt.saved_draft = draft && *draft ? strdup(draft) : NULL;
        free(a->pt.saved_last_reply);
        a->pt.saved_last_reply = a->last_reply;
        a->last_reply = NULL;
    } else {
        free(a->last_reply);
        a->last_reply = NULL;
    }
    tui_editor_clear(a->ed);
    if (a->ag.on) {
        ag_close(a);
    }
    a->ov = OV_NONE;
    a->picking = 0;
    if (a->mp_open) {
        picker_close(a);
    }
    pt_hydrate(a, data);
    a->pt.standalone = standalone;
    a->pt.on = 1;
    a->pt.turn_t0 = strcmp(a->pt.state, "running") == 0 ? now_ms() : 0;
    a->pt.cancelled = 0;
    sync_progress(a);
    if (strcmp(a->pt.state, "requires_action") == 0) {
        term_status_set(a, "blocked", "permission",
                        a->pt.perm_title[0] ? a->pt.perm_title : "permission required");
    } else if (!a->working && strcmp(a->pt.state, "running") != 0) {
        term_status_set(a, "idle", NULL, NULL);
    }
    redraw_transcript(a);
    (void)tui_render_edge(a->r, 1);
}

static int portal_ensure_live(app *a) {
    char err[PIC_ERR_CAP] = "";
    char *m, *data;
    if (!a->pt.on || !a->pt.id[0]) {
        return -1;
    }
    if (a->pt.live && strcmp(a->pt.state, "stopped") != 0 && strcmp(a->pt.state, "failed") != 0) {
        return 0;
    }
    if (!a->pt.resumable) {
        pt_notice(a, RED, "This session cannot be resumed; start a new one with /portal %s",
                  a->pt.harness[0] ? a->pt.harness : "pic");
        return -1;
    }
    m = cl_member("subagentId", a->pt.id);
    data = m ? cl_ask("resume_subagent", m, err, sizeof err) : NULL;
    free(m);
    if (!data) {
        pt_notice(a, RED, "Could not resume session: %s", err[0] ? err : "resume failed");
        return -1;
    }
    {
        char *st = cl_get(data, "$.subagent.state"), *mdl = cl_get(data, "$.subagent.model"),
             *eff = cl_get(data, "$.subagent.thinking"), *pm = cl_get(data, "$.subagent.permissionMode"),
             *avm = cl_get(data, "$.subagent.availableModels"), *ave = cl_get(data, "$.subagent.availableEfforts");
        a->pt.live = 1;
        a->pt.resumable = 0;
        a->pt.error[0] = '\0';
        ag_sanitize_impl(st && *st ? st : "idle", a->pt.state, sizeof a->pt.state, sizeof a->pt.state - 1, 0);
        if (mdl && *mdl) {
            ag_sanitize_impl(mdl, a->pt.model, sizeof a->pt.model, sizeof a->pt.model - 1, 0);
        }
        if (eff && *eff) {
            ag_sanitize_impl(eff, a->pt.effort, sizeof a->pt.effort, sizeof a->pt.effort - 1, 0);
        }
        if (pm && *pm) {
            ag_sanitize_impl(pm, a->pt.perm_mode, sizeof a->pt.perm_mode, sizeof a->pt.perm_mode - 1, 0);
        }
        if (avm && *avm) {
            ag_sanitize_impl(avm, a->pt.available_models, sizeof a->pt.available_models,
                             sizeof a->pt.available_models - 1, 0);
        }
        if (ave && *ave) {
            ag_sanitize_impl(ave, a->pt.available_efforts, sizeof a->pt.available_efforts,
                             sizeof a->pt.available_efforts - 1, 0);
        }
        free(st);
        free(mdl);
        free(eff);
        free(pm);
        free(avm);
        free(ave);
    }
    free(data);
    sync_progress(a);
    ag_drain_push(a);
    return 0;
}

static int portal_open_ex(app *a, const char *id, int in_panel, int standalone, int is_start, int quiet_not_found,
                          char *err_out, size_t err_cap) {
    char err[PIC_ERR_CAP] = "";
    char rerr[PIC_ERR_CAP] = "";
    char *m = cl_member("subagentId", id);
    char *data = m ? cl_ask("inspect_subagent", m, err, sizeof err) : NULL;
    free(m);
    if (!data) {
        if (err_out && err_cap) {
            (void)snprintf(err_out, err_cap, "%s", err);
        }
        if (!quiet_not_found) {
            if (in_panel) {
                ag_note(a, 1, "%s%s", err[0] ? err : "cannot open portal", "");
            } else if (a->pt.on) {
                pt_notice(a, RED, "%s", err[0] ? err : "cannot open portal");
            } else {
                int had_hdr = a->header_shown;
                ensure_header(a);
                notice(a, RED, "%s", err[0] ? err : "cannot open portal");
                if (had_hdr && is_start) {
                    redraw_transcript(a);
                }
            }
        }
        return -1;
    }
    {
        char *lv_s = cl_get(data, "$.subagent.live"), *res_s = cl_get(data, "$.subagent.resumable"),
             *cid = cl_get(data, "$.subagent.id");
        int is_live = lv_s && (strcmp(lv_s, "1") == 0 || strcmp(lv_s, "true") == 0);
        int is_resumable = res_s && (strcmp(res_s, "1") == 0 || strcmp(res_s, "true") == 0);
        if (!is_live && is_resumable) {
            char *rm = cl_member("subagentId", cid && *cid ? cid : id);
            char *rdata = rm ? cl_ask("resume_subagent", rm, rerr, sizeof rerr) : NULL;
            free(rm);
            if (rdata) {
                free(data);
                data = rdata;
                rerr[0] = '\0';
                ag_drain_push(a);
            }
        }
        free(lv_s);
        free(res_s);
        free(cid);
    }
    portal_enter_data(a, data, standalone);
    free(data);
    if (rerr[0]) {
        pt_notice(a, YELLOW, "Could not resume session (%s); showing saved transcript.", rerr);
    }
    return 0;
}

static int portal_open(app *a, const char *id, int in_panel) {
    return portal_open_ex(a, id, in_panel, 0, 0, 0, NULL, 0);
}

static int portal_open_start(app *a, const char *id, int standalone) {
    return portal_open_ex(a, id, 0, standalone, 1, 0, NULL, 0);
}

static const char *pt_map_perm(const char *raw) {
    if (!raw || !*raw) {
        return NULL;
    }
    if (strcmp(raw, "read-only") == 0) {
        return "read-only";
    }
    if (strcmp(raw, "ask-edits") == 0) {
        return "ask-edits";
    }
    if (strcmp(raw, "ask-user") == 0 || strcmp(raw, "ask-all") == 0) {
        return "ask-user";
    }
    if (strcmp(raw, "allow") == 0) {
        return "allow";
    }
    return NULL;
}

static int portal_spawn_and_open(app *a, const char *harness, const char *perm_override, int standalone) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data, *sid;
    const char *raw_pm = (perm_override && *perm_override)                                                ? perm_override
                         : a->perm_next[0]                                                                ? a->perm_next
                         : (a->perm[0] && (!a->perm_conv[0] || strcmp(a->perm_conv, a->conversation) == 0)) ? a->perm
                         : (a->o && a->o->permission_mode && a->o->permission_mode[0])                    ? a->o->permission_mode
                                                                                                          : NULL;
    const char *pm = pt_map_perm(raw_pm);
    sqlite3_str_appendall(t, "\"harness\":");
    cl_quote_to(t, harness);
    sqlite3_str_appendall(t, ",\"portal\":true");
    if (strcmp(harness, "pic") == 0 && a->model[0]) {
        sqlite3_str_appendall(t, ",\"model\":");
        cl_quote_to(t, a->model);
    }
    if (pm) {
        sqlite3_str_appendall(t, ",\"permissionMode\":");
        cl_quote_to(t, pm);
    }
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("spawn_subagent", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        if (a->pt.on) {
            pt_notice(a, RED, "portal: %s", err[0] ? err : "failed to start harness");
        } else {
            int had_hdr = a->header_shown;
            ensure_header(a);
            notice(a, RED, "portal: %s", err[0] ? err : "failed to start harness");
            if (had_hdr && standalone) {
                redraw_transcript(a);
            }
        }
        return -1;
    }
    sid = cl_get(data, "$.id");
    free(data);
    if (!sid || !*sid) {
        free(sid);
        if (a->pt.on) {
            pt_notice(a, RED, "portal: spawn_subagent returned no id");
        } else {
            int had_hdr = a->header_shown;
            ensure_header(a);
            notice(a, RED, "portal: spawn_subagent returned no id");
            if (had_hdr && standalone) {
                redraw_transcript(a);
            }
        }
        return -1;
    }
    ag_drain_push(a);
    {
        int rc = portal_open(a, sid, 0);
        if (rc == 0) {
            a->pt.standalone = standalone;
        } else if (!a->pt.on) {
            int had_hdr = a->header_shown;
            ensure_header(a);
            if (had_hdr && standalone) {
                redraw_transcript(a);
            }
        }
        free(sid);
        return rc;
    }
}

static void portal_close(app *a) {
    if (!a->pt.on) {
        return;
    }
    if (a->mp_open) {
        picker_close(a);
    }
    /* Populate header into a->tr silently while a->pt.on is still 1 so redraw_transcript renders once. */
    ensure_header(a);
    a->pt.on = 0;
    a->pt.standalone = 0;
    a->pt.live = 0;
    a->pt.resumable = 0;
    a->pt.id[0] = '\0';
    a->pt.effort[0] = '\0';
    a->pt.available_models[0] = '\0';
    a->pt.available_efforts[0] = '\0';
    a->pt.live_tool_on = 0;
    a->pt.live_tool_title[0] = '\0';
    a->pt.turn_t0 = 0;
    a->pt.cancelled = 0;
    text_clear(&a->pt.stream);
    text_clear(&a->pt.thinking);
    pt_qfree(a);
    sync_progress(a);
    if (!a->working && !a->prog_done_shown) {
        term_status_set(a, "idle", NULL, NULL);
    }
    free(a->last_reply);
    a->last_reply = a->pt.saved_last_reply;
    a->pt.saved_last_reply = NULL;
    tui_editor_clear(a->ed);
    if (a->pt.saved_draft) {
        tui_editor_set(a->ed, a->pt.saved_draft);
        free(a->pt.saved_draft);
        a->pt.saved_draft = NULL;
    }
    redraw_transcript(a);
    (void)tui_render_edge(a->r, 1);
}

static void portal_free(app *a) {
    pt_qfree(a);
    free(a->pt.stream.buf);
    free(a->pt.thinking.buf);
    free(a->pt.saved_draft);
    free(a->pt.saved_last_reply);
    if (a->pt.tr) {
        tui_transcript_free(a->pt.tr);
        a->pt.tr = NULL;
    }
    memset(&a->pt, 0, sizeof a->pt);
}

static void portal_on_update(app *a, const char *ev) {
    char *st = jget(a, ev, "$.state"), *atool = jget(a, ev, "$.activeTool"),
         *ptitle = jget(a, ev, "$.pendingPermTitle"), *dk = jget(a, ev, "$.deltaKind"),
         *delta = jget(a, ev, "$.delta"), *cost_s = jget(a, ev, "$.costUsd"),
         *mdl = jget(a, ev, "$.model"), *eff = jget(a, ev, "$.thinking"),
         *pm = jget(a, ev, "$.permissionMode"), *tit = jget(a, ev, "$.title"),
         *qw = jget(a, ev, "$.quotaWindows");
    long long tc = jnum(a, ev, "$.toolCount"), cu = jnum(a, ev, "$.contextUsed"), cs = jnum(a, ev, "$.contextSize");
    int hc = (int)jnum(a, ev, "$.hasCost");
    char prev_state[24];
    (void)snprintf(prev_state, sizeof prev_state, "%s", a->pt.state);

    if (st && *st) {
        ag_sanitize_impl(st, a->pt.state, sizeof a->pt.state, sizeof a->pt.state - 1, 0);
        if (strcmp(st, "running") == 0 || strcmp(st, "requires_action") == 0 || strcmp(st, "idle") == 0) {
            a->pt.live = 1;
            a->pt.resumable = 0;
        } else if (strcmp(st, "stopped") == 0 || strcmp(st, "failed") == 0) {
            a->pt.live = 0;
            a->pt.resumable = 1;
        }
    }
    if (mdl && *mdl) {
        ag_sanitize_impl(mdl, a->pt.model, sizeof a->pt.model, sizeof a->pt.model - 1, 0);
    }
    if (eff && *eff) {
        ag_sanitize_impl(eff, a->pt.effort, sizeof a->pt.effort, sizeof a->pt.effort - 1, 0);
    }
    if (pm && *pm) {
        ag_sanitize_impl(pm, a->pt.perm_mode, sizeof a->pt.perm_mode, sizeof a->pt.perm_mode - 1, 0);
    }
    if (tit && *tit) {
        ag_sanitize_impl(tit, a->pt.title, sizeof a->pt.title, sizeof a->pt.title - 1, 0);
    }
    ag_sanitize_impl(atool ? atool : "", a->pt.active_tool, sizeof a->pt.active_tool, sizeof a->pt.active_tool - 1, 0);
    ag_sanitize_impl(ptitle ? ptitle : "", a->pt.perm_title, sizeof a->pt.perm_title, sizeof a->pt.perm_title - 1, 0);
    if (tc >= 0) {
        a->pt.tool_count = (int)tc;
    }
    if (cu > 0) {
        a->pt.ctx_used = cu;
    }
    if (cs > 0) {
        a->pt.ctx_size = cs;
    }
    if (hc) {
        a->pt.has_cost = 1;
        a->pt.cost_usd = cost_s ? strtod(cost_s, NULL) : a->pt.cost_usd;
    }
    if (qw && qw[0] == '[' && strcmp(qw, "[]") != 0) {
        (void)snprintf(a->pt.quota_json, sizeof a->pt.quota_json, "%s", qw);
    }

    if (dk && strcmp(dk, "user") == 0) {
        pt_flush_live(a);
        a->pt.live_tool_on = 0;
        a->pt.live_tool_title[0] = '\0';
        if (delta && *delta) {
            char *clean = ag_sanitize_ml_alloc(delta);
            if (a->pt.nqueued > 0 && a->pt.queued[0]) {
                char *qclean = ag_sanitize_ml_alloc(a->pt.queued[0]);
                size_t clen = clean ? strlen(clean) : 0;
                int match = (strcmp(a->pt.queued[0], delta) == 0) ||
                            (qclean && clean && clen > 0 && strncmp(qclean, clean, clen) == 0);
                free(qclean);
                if (match) {
                    free(a->pt.queued[0]);
                    if (a->pt.nqueued > 1) {
                        memmove(a->pt.queued, a->pt.queued + 1, (size_t)(a->pt.nqueued - 1) * sizeof a->pt.queued[0]);
                    }
                    a->pt.nqueued--;
                }
            }
            pt_commit_user(a, clean ? clean : "");
            free(clean);
        }
    } else if (dk && strcmp(dk, "thought") == 0) {
        if (delta && *delta) {
            char *clean = ag_sanitize_ml_alloc(delta);
            if (clean && *clean) {
                (void)text_add(&a->pt.thinking, clean, strlen(clean));
            }
            free(clean);
        }
    } else if (dk && strcmp(dk, "text") == 0) {
        if (a->pt.thinking.len) {
            pt_commit_thinking(a, a->pt.thinking.buf);
            text_clear(&a->pt.thinking);
        }
        if (delta && *delta) {
            char *clean = ag_sanitize_ml_alloc(delta);
            if (clean && *clean) {
                (void)text_add(&a->pt.stream, clean, strlen(clean));
            }
            free(clean);
        }
    } else if (dk && strcmp(dk, "tool") == 0) {
        pt_flush_live(a);
        if (delta && *delta) {
            char clean[256];
            ag_sanitize_impl(delta, clean, sizeof clean, sizeof clean - 1, 0);
            char *lp = strrchr(clean, '(');
            int is_done = 0, is_err = 0;
            if (lp && lp > clean && lp[-1] == ' ') {
                if (strcmp(lp, "(completed)") == 0) {
                    is_done = 1;
                    lp[-1] = '\0';
                } else if (strcmp(lp, "(failed)") == 0 || strcmp(lp, "(cancelled)") == 0) {
                    is_done = 1;
                    is_err = 1;
                    lp[-1] = '\0';
                } else if (strcmp(lp, "(in_progress)") == 0 || strcmp(lp, "(pending)") == 0) {
                    lp[-1] = '\0';
                }
            }
            if (is_done) {
                const char *show = clean;
                if ((!show[0] || strcmp(show, "tool") == 0) && a->pt.live_tool_title[0]) {
                    show = a->pt.live_tool_title;
                }
                a->pt.live_tool_on = 0;
                pt_commit_tool(a, show, is_err ? TUI_TOOL_ERROR : TUI_TOOL_OK);
                a->pt.live_tool_title[0] = '\0';
            } else {
                a->pt.live_tool_on = 1;
                if (clean[0] && (strcmp(clean, "tool") != 0 || !a->pt.live_tool_title[0])) {
                    (void)snprintf(a->pt.live_tool_title, sizeof a->pt.live_tool_title, "%s", clean);
                }
            }
        }
    } else if (dk && strcmp(dk, "error") == 0) {
        pt_flush_live(a);
        a->pt.live_tool_on = 0;
        a->pt.live_tool_title[0] = '\0';
        pt_qfree(a);
        if (delta && *delta) {
            ag_sanitize_impl(delta, a->pt.error, sizeof a->pt.error, sizeof a->pt.error - 1, 0);
            pt_notice(a, RED, "Error: %s", a->pt.error);
        }
    } else {
        /* State or usage transition */
        int settled = strcmp(a->pt.state, "idle") == 0 || strcmp(a->pt.state, "done") == 0 ||
                      strcmp(a->pt.state, "failed") == 0 || strcmp(a->pt.state, "stopped") == 0;
        if (settled || strcmp(a->pt.state, "requires_action") == 0) {
            pt_flush_live(a);
            if (settled) {
                a->pt.live_tool_on = 0;
                a->pt.live_tool_title[0] = '\0';
                pt_qfree(a);
            }
        }
        if (strcmp(a->pt.state, "failed") == 0 && strcmp(prev_state, "failed") != 0) {
            char *m = cl_member("subagentId", a->pt.id);
            char *data = m ? cl_ask("inspect_subagent", m, NULL, 0) : NULL;
            free(m);
            if (data) {
                char *em = cl_get(data, "$.subagent.error");
                if (em && *em) {
                    ag_sanitize_impl(em, a->pt.error, sizeof a->pt.error, sizeof a->pt.error - 1, 0);
                    pt_notice(a, RED, "Error: %s", a->pt.error);
                }
                free(em);
                free(data);
            }
        }
    }

    if (strcmp(a->pt.state, prev_state) != 0) {
        int was_busy = strcmp(prev_state, "running") == 0 || strcmp(prev_state, "requires_action") == 0;
        if (strcmp(a->pt.state, "running") == 0) {
            if (!was_busy || !a->pt.turn_t0) {
                a->pt.turn_t0 = now_ms();
            }
            a->pt.cancelled = 0;
            sync_progress(a);
        } else if (strcmp(a->pt.state, "requires_action") == 0) {
            sync_progress(a);
            term_status_set(a, "blocked", "permission",
                            a->pt.perm_title[0] ? a->pt.perm_title : "permission required");
            done_signal_for(a, a->pt.turn_t0, "permission required");
        } else if (was_busy && (strcmp(a->pt.state, "idle") == 0 || strcmp(a->pt.state, "done") == 0)) {
            int was_cancel = a->pt.cancelled;
            a->pt.cancelled = 0;
            sync_progress(a);
            if (was_cancel) {
                term_status_set(a, "idle", NULL, NULL);
            } else {
                term_status_set(a, "done", NULL, "reply ready");
                done_signal_for(a, a->pt.turn_t0, "reply ready");
            }
            a->pt.turn_t0 = 0;
        } else if (was_busy && strcmp(a->pt.state, "failed") == 0) {
            int was_cancel = a->pt.cancelled;
            a->pt.cancelled = 0;
            sync_progress(a);
            if (was_cancel) {
                term_status_set(a, "idle", NULL, NULL);
            } else {
                term_status_set(a, "error", NULL, a->pt.error[0] ? a->pt.error : "request failed");
                done_signal_for(a, a->pt.turn_t0, "request failed");
            }
            a->pt.turn_t0 = 0;
        } else if (was_busy && strcmp(a->pt.state, "stopped") == 0) {
            a->pt.cancelled = 0;
            sync_progress(a);
            term_status_set(a, "idle", NULL, NULL);
            a->pt.turn_t0 = 0;
        }
    }

    free(st);
    free(atool);
    free(ptitle);
    free(dk);
    free(delta);
    free(cost_s);
    free(mdl);
    free(eff);
    free(pm);
    free(tit);
    free(qw);
}

static void ag_on_update(app *a, const char *ev) {
    char *sid = jget(a, ev, "$.subagentId"), *psess = jget(a, ev, "$.parentSession"),
         *st = jget(a, ev, "$.state");
    int same_conv = !a->conversation[0] || !psess || !*psess || strcmp(psess, a->conversation) == 0;
    if (sid && *sid && same_conv) {
        int active = st && (strcmp(st, "running") == 0 || strcmp(st, "requires_action") == 0);
        if (active) {
            struct ag_hud_entry *e = ag_hud_upsert(a, sid);
            if (e) {
                char *kind = jget(a, ev, "$.kind"), *har = jget(a, ev, "$.harness"),
                     *trans = jget(a, ev, "$.transport"), *ctxm = jget(a, ev, "$.contextMode"),
                     *title = jget(a, ev, "$.title"), *atool = jget(a, ev, "$.activeTool"),
                     *ptitle = jget(a, ev, "$.pendingPermTitle"), *cost_s = jget(a, ev, "$.costUsd");
                ag_sanitize_impl(psess ? psess : "", e->parent_session, sizeof e->parent_session, sizeof e->parent_session - 1, 0);
                ag_sanitize_impl(kind ? kind : "subagent", e->kind, sizeof e->kind, sizeof e->kind - 1, 0);
                ag_sanitize_impl(har ? har : "pic", e->harness, sizeof e->harness, sizeof e->harness - 1, 0);
                ag_sanitize_impl(trans ? trans : "stdio", e->transport, sizeof e->transport, sizeof e->transport - 1, 0);
                ag_sanitize_impl(ctxm ? ctxm : "fresh", e->context_mode, sizeof e->context_mode, sizeof e->context_mode - 1, 0);
                ag_sanitize_impl(title ? title : "", e->title, sizeof e->title, sizeof e->title - 1, 0);
                ag_sanitize_impl(st, e->state, sizeof e->state, sizeof e->state - 1, 0);
                ag_sanitize_impl(atool ? atool : "", e->active_tool, sizeof e->active_tool, sizeof e->active_tool - 1, 0);
                ag_sanitize_impl(ptitle ? ptitle : "", e->perm_title, sizeof e->perm_title, sizeof e->perm_title - 1, 0);
                e->tool_count = (int)jnum(a, ev, "$.toolCount");
                {
                    long long sm = jnum(a, ev, "$.startedMs");
                    if (sm > 0) {
                        e->started_ms = sm;
                    }
                }
                e->updated_ms = jnum(a, ev, "$.updatedMs");
                e->has_cost = (int)jnum(a, ev, "$.hasCost");
                e->cost_usd = cost_s ? strtod(cost_s, NULL) : e->cost_usd;
                e->ctx_used = jnum(a, ev, "$.contextUsed");
                e->ctx_size = jnum(a, ev, "$.contextSize");
                free(kind);
                free(har);
                free(trans);
                free(ctxm);
                free(title);
                free(atool);
                free(ptitle);
                free(cost_s);
            }
        } else {
            ag_hud_remove(a, sid);
        }
        ag_hud_recount(a);
        if (a->ag.on && !a->ag.steer_id[0]) {
            ag_build(a);
        }
    }
    if (a->pt.on && sid && strcmp(a->pt.id, sid) == 0) {
        portal_on_update(a, ev);
    }
    free(sid);
    free(psess);
    free(st);
}

static void pt_footer_row_ex(tui_lines *tail, const char *left, const char *qtxt, const char *qcol, const char *right,
                             int cols) {
    size_t c = cols > 1 ? (size_t)cols : 1;
    size_t rw = right ? tui_width(right, strlen(right)) : 0;
    app_text t = {NULL, 0, 0};
    (void)text_add(&t, DIM, strlen(DIM));
    if (right && *right && rw + 2 < c) {
        size_t maxl = c - rw - 2;
        size_t lfit = left ? tui_fit(left, strlen(left), maxl) : 0;
        size_t lfw = left ? tui_width(left, lfit) : 0;
        if (lfit > 0) {
            (void)text_add(&t, left, lfit);
        }
        if (qtxt && *qtxt && lfw < maxl) {
            const char *sep = lfw > 0 ? " \xc2\xb7 " : "";
            size_t sepw = lfw > 0 ? 3u : 0u;
            if (lfw + sepw + 4 <= maxl) {
                size_t qmax = maxl - lfw - sepw;
                size_t qfit = tui_fit(qtxt, strlen(qtxt), qmax);
                size_t qfw = tui_width(qtxt, qfit);
                if (qfit > 0) {
                    if (sepw) {
                        (void)text_add(&t, sep, strlen(sep));
                    }
                    if (qcol && *qcol && strcmp(qcol, DIM) != 0) {
                        (void)text_add(&t, RESET, strlen(RESET));
                        (void)text_add(&t, qcol, strlen(qcol));
                    }
                    (void)text_add(&t, qtxt, qfit);
                    if (qcol && *qcol && strcmp(qcol, DIM) != 0) {
                        (void)text_add(&t, RESET, strlen(RESET));
                        (void)text_add(&t, DIM, strlen(DIM));
                    }
                    lfw += sepw + qfw;
                }
            }
        }
        for (size_t i = lfw + rw; i < c; i++) {
            (void)text_add(&t, " ", 1);
        }
        (void)text_add(&t, right, strlen(right));
    } else {
        const char *s = (left && *left) ? left : ((qtxt && *qtxt) ? qtxt : (right ? right : ""));
        size_t fit = tui_fit(s, strlen(s), c);
        (void)text_add(&t, s, fit);
    }
    (void)text_add(&t, RESET, strlen(RESET));
    (void)tui_lines_add(tail, t.buf ? t.buf : "", t.len);
    free(t.buf);
}

static void pt_footer_row(tui_lines *tail, const char *left, const char *right, int cols) {
    pt_footer_row_ex(tail, left, NULL, NULL, right, cols);
}

static void portal_draw_dock(app *a, tui_lines *tail, int *crow, int *ccol, const char *spinner) {
    char bst_buf[320], line[512];
    const char *bsgr = DIM, *bst = "", *rule_title = a->pt.id;
    int is_run = strcmp(a->pt.state, "running") == 0;
    int is_perm = strcmp(a->pt.state, "requires_action") == 0;
    size_t cols = a->cols > 2 ? (size_t)a->cols : 2;
    size_t before;
    int er = 0, ec = 0;

    if (is_perm) {
        char pclip[256];
        ag_sanitize_1line(a->pt.perm_title[0] ? a->pt.perm_title : "action required", pclip, sizeof pclip, 80);
        (void)snprintf(line, sizeof line,
                       "\xe2\x9a\xa0 Permission required: %s  [a] allow \xc2\xb7 [A] allow always \xc2\xb7 [d] deny", pclip);
        add_fit(tail, YELLOW, line, a->cols);
    }
    if (a->pt.nqueued > 0) {
        for (int i = 0; i < a->pt.nqueued; i++) {
            char qclip[400];
            ag_sanitize_1line(a->pt.queued[i] ? a->pt.queued[i] : "", qclip, sizeof qclip,
                              a->cols > 12 ? (size_t)(a->cols - 10) : 20);
            (void)snprintf(line, sizeof line, " Queued: %s", qclip);
            add_fit(tail, DIM, line, a->cols);
        }
    }

    if (a->flash[0] && now_ms() < a->flash_until) {
        bst = a->flash;
    } else if (a->mouse_released) {
        bst = a->released_why ? a->released_why : MOUSE_RELEASED;
    } else if (is_run) {
        (void)snprintf(bst_buf, sizeof bst_buf, "%s Working\xe2\x80\xa6 (esc to cancel)", spinner);
        bst = bst_buf;
        if (a->pt.active_tool[0]) {
            rule_title = a->pt.active_tool;
        }
    } else if (is_perm) {
        bst = "\xe2\x9a\xa0 Waiting for permission (a / A / d, or esc to cancel)";
        bsgr = YELLOW;
    } else if (strcmp(a->pt.state, "idle") == 0 || strcmp(a->pt.state, "done") == 0) {
        bst = "";
    } else {
        bst = a->pt.state;
        bsgr = strcmp(a->pt.state, "failed") == 0 ? RED : DIM;
    }

    (void)tui_border_line_titled(CYAN, bsgr, bst, rule_title, cols, tail);
    before = tail->n;
    if (tui_editor_render(a->ed, cols, tail, &er, &ec) == 0) {
        *crow = (int)before + er;
        *ccol = ec;
    }
    (void)tui_border_line_in(CYAN, NULL, "", cols, tail);
    menu_lines(a, tail);

    /* Calm 2-line Portal footer matching native pic's 2-line layout. */
    {
        char badge[32], f1l[320], f2l[256], f2r[288];
        const char *f1r = a->pt.standalone ? "ctrl+d exit \xc2\xb7 ctrl+b pic" : "ctrl+b back";
        const char *mdl = a->pt.model[0] ? a->pt.model : (a->pt.harness[0] ? a->pt.harness : "pic");
        const char *st = a->pt.state[0] ? a->pt.state : "idle";
        size_t n = 0;

        ag_kind_badge(a->pt.kind, a->pt.transport, a->pt.context_mode, badge, sizeof badge);
        (void)snprintf(f1l, sizeof f1l, "\xe2\xac\xa1 portal \xc2\xb7 %s %s (%s)", badge, a->pt.id,
                       a->pt.perm_mode[0] ? a->pt.perm_mode : "allow");
        pt_footer_row(tail, f1l, f1r, a->cols);

        f2l[0] = '\0';
        if (a->pt.tool_count > 0 && n < sizeof f2l) {
            n += (size_t)snprintf(f2l + n, sizeof f2l - n, "%s%d tool%s", n ? " \xc2\xb7 " : "", a->pt.tool_count,
                                  a->pt.tool_count == 1 ? "" : "s");
        }
        if (a->pt.ctx_size > 0 && a->pt.ctx_used > 0 && n < sizeof f2l) {
            char csz[24];
            tui_fmt_tokens(a->pt.ctx_size, csz, sizeof csz);
            n += (size_t)snprintf(f2l + n, sizeof f2l - n, "%s%.1f%%/%s", n ? " \xc2\xb7 " : "",
                                  100.0 * (double)a->pt.ctx_used / (double)a->pt.ctx_size, csz);
        }
        if (a->pt.has_cost && n < sizeof f2l) {
            (void)snprintf(f2l + n, sizeof f2l - n, "%s$%.3f", n ? " \xc2\xb7 " : "", a->pt.cost_usd);
        }
        if (a->pt.effort[0]) {
            (void)snprintf(f2r, sizeof f2r, "%s \xc2\xb7 %s \xc2\xb7 %s", mdl, a->pt.effort, st);
        } else {
            (void)snprintf(f2r, sizeof f2r, "%s \xc2\xb7 %s", mdl, st);
        }
        for (int i = 0; i < 6; i++) {
            a->ft_hit[i] = -1;
        }
        {
            size_t c = a->cols > 1 ? (size_t)a->cols : 1;
            size_t rw = tui_width(f2r, strlen(f2r));
            if (rw + 2 < c) {
                int x0 = (int)(c - rw);
                size_t mw = tui_width(mdl, strlen(mdl));
                a->ft_hit[0] = x0;
                a->ft_hit[1] = x0 + (int)mw;
                if (a->pt.effort[0]) {
                    size_t ew = tui_width(a->pt.effort, strlen(a->pt.effort));
                    a->ft_hit[2] = x0 + (int)mw + 3;
                    a->ft_hit[3] = a->ft_hit[2] + (int)ew;
                }
            }
        }
        {
            char qtxt[280] = "";
            const char *qcol = DIM;
            if (a->pt.quota_json[0] == '[') {
                pic_quota_window wins[PIC_QUOTA_MAX_WINDOWS];
                int nw = pic_cred_windows_decode(a->pt.quota_json, wins, PIC_QUOTA_MAX_WINDOWS);
                if (nw > 0) {
                    long long now = key_wall_ms();
                    int exh = 0, warn = 0;
                    for (int i = 0; i < nw; i++) {
                        int expired = wins[i].reset_ms > 0 && wins[i].reset_ms <= now;
                        if (!expired) {
                            if (wins[i].used_pct >= 100.0) {
                                exh = 1;
                            } else if (wins[i].used_pct >= 75.0) {
                                warn = 1;
                            }
                        }
                    }
                    qcol = exh ? RED : (warn ? YELLOW : DIM);
                    pic_cred_windows_detail(wins, nw, now, qtxt, sizeof qtxt);
                    size_t c = a->cols > 1 ? (size_t)a->cols : 1;
                    size_t rw = tui_width(f2r, strlen(f2r));
                    size_t lw = tui_width(f2l, strlen(f2l));
                    size_t sepw = lw > 0 ? 3u : 0u;
                    size_t avail = c > rw + 2 + lw + sepw ? c - rw - 2 - lw - sepw : 0;
                    if (qtxt[0] && tui_width(qtxt, strlen(qtxt)) > avail) {
                        char qshort[220] = "";
                        pic_cred_windows_cli(wins, nw, now, qshort, sizeof qshort);
                        if (qshort[0] && tui_width(qshort, strlen(qshort)) < tui_width(qtxt, strlen(qtxt))) {
                            (void)snprintf(qtxt, sizeof qtxt, "%s", qshort);
                        }
                    }
                }
            }
            pt_footer_row_ex(tail, f2l, qtxt[0] ? qtxt : NULL, qcol, f2r, a->cols);
        }
    }
}

static void portal_draw_live(app *a, tui_lines *live, int budget, const char *spinner) {
    size_t cols = transcript_cols(a);
    if (a->pt.thinking.len) {
        tui_lines t = {NULL, 0, 0};
        (void)tui_thinking_lines(a->pt.thinking.buf, a->hide_thinking, cols, &t);
        for (size_t i = t.n > (size_t)budget ? t.n - (size_t)budget : 0; i < t.n; i++) {
            (void)tui_lines_add(live, t.lines[i], strlen(t.lines[i]));
        }
        tui_lines_clear(&t);
    }
    if (a->pt.stream.len) {
        tui_lines s = {NULL, 0, 0};
        tui_md_opts o;
        md_opts(a, &o);
        (void)tui_markdown(a->pt.stream.buf, a->pt.stream.len, cols, &o, &s);
        for (size_t i = s.n > (size_t)budget ? s.n - (size_t)budget : 0; i < s.n; i++) {
            (void)tui_lines_add(live, s.lines[i], strlen(s.lines[i]));
        }
        tui_lines_clear(&s);
    }
    if (a->pt.live_tool_on && a->pt.live_tool_title[0]) {
        char tline[256];
        (void)snprintf(tline, sizeof tline, "%s %s", spinner, a->pt.live_tool_title);
        add_fit(live, YELLOW, tline, (int)cols);
    }
    if (live->n > 0) {
        (void)tui_lines_add(live, "", 0);
    }
}

static void pt_commit_image(app *a, const unsigned char *data, size_t len, const char *mime, const char *filename) {
    tui_lines l = {NULL, 0, 0};
    if (!a->pt.tr || !data || !len) {
        return;
    }
    (void)tui_transcript_image(a->pt.tr, data, len, mime, filename);
    if (tui_image_render(data, len, mime, filename, (int)transcript_cols(a), app_image_max_rows(a), a->cell_w,
                         a->cell_h, a->img_proto, a->show_images, &l) == 0 &&
        l.n > 0) {
        pt_commit_lines(a, &l);
    }
    tui_lines_clear(&l);
}

static void portal_send_prompt(app *a, const char *msg, int interrupt, const tui_attachment *images, size_t nimages) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t;
    char *m, *data;
    int was_running;
    if (portal_ensure_live(a) != 0) {
        tui_editor_set(a->ed, msg);
        return;
    }
    t = sqlite3_str_new(NULL);
    was_running = strcmp(a->pt.state, "running") == 0 || strcmp(a->pt.state, "requires_action") == 0;
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, a->pt.id);
    sqlite3_str_appendall(t, ",\"message\":");
    cl_quote_to(t, msg);
    sqlite3_str_appendall(t, interrupt ? ",\"delivery\":\"interrupt\"" : ",\"delivery\":\"queue\"");
    if (nimages > 0 && images) {
        sqlite3_str_appendall(t, ",\"images\":[");
        for (size_t i = 0; i < nimages && i < PIC_REQUEST_IMAGES; i++) {
            const char *mime = pic_image_sniff(images[i].data, images[i].len);
            char *b64 = malloc(4 * ((images[i].len + 2) / 3) + 1);
            if (!mime || !b64) {
                free(b64);
                sqlite3_free(sqlite3_str_finish(t));
                pt_notice(a, RED, "%s", !mime ? "attached image is not in a supported format" : "out of memory");
                tui_editor_set(a->ed, msg);
                return;
            }
            (void)pic_base64_encode(images[i].data, images[i].len, b64);
            sqlite3_str_appendf(t, "%s{\"type\":\"image\",\"data\":\"%s\",\"mimeType\":\"%s\"}", i ? "," : "", b64,
                                mime);
            free(b64);
        }
        sqlite3_str_appendall(t, "]");
    }
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("steer_subagent", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        pt_notice(a, RED, "%s", err[0] ? err : "cannot send message to subagent");
        tui_editor_set(a->ed, msg);
        return;
    }
    free(data);
    if (nimages > 0 && images) {
        size_t shown = nimages < PIC_REQUEST_IMAGES ? nimages : PIC_REQUEST_IMAGES;
        for (size_t i = 0; i < shown; i++) {
            pt_commit_image(a, images[i].data, images[i].len, pic_image_sniff(images[i].data, images[i].len), NULL);
        }
    }
    if (interrupt) {
        pt_qfree(a);
        (void)snprintf(a->pt.state, sizeof a->pt.state, "running");
        a->pt.turn_t0 = now_ms();
        a->pt.cancelled = 0;
        sync_progress(a);
        flash_for(a, "Interrupted and steered", 1500);
    } else if (was_running) {
        if (a->pt.nqueued < MAX_QUEUED) {
            char *dup = strdup(msg);
            if (dup) {
                a->pt.queued[a->pt.nqueued++] = dup;
            }
        }
    } else {
        (void)snprintf(a->pt.state, sizeof a->pt.state, "running");
        a->pt.turn_t0 = now_ms();
        a->pt.cancelled = 0;
        sync_progress(a);
    }
    ag_drain_push(a);
}

static void portal_decide_perm(app *a, const char *decision) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data;
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, a->pt.id);
    sqlite3_str_appendall(t, ",\"decision\":");
    cl_quote_to(t, decision);
    sqlite3_str_appendall(t, ",\"by\":\"terminal\"");
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("decide_subagent_permission", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        pt_notice(a, RED, "%s", err[0] ? err : "cannot decide permission");
        return;
    }
    free(data);
    flash_for(a, strcmp(decision, "allow") == 0 ? "Permission allowed"
                 : strcmp(decision, "allow_always") == 0 ? "Permission allowed always" : "Permission denied", 1500);
    ag_drain_push(a);
}

static void portal_cancel_turn(app *a, const char *flash_msg) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t = sqlite3_str_new(NULL);
    char *m, *data;
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, a->pt.id);
    sqlite3_str_appendall(t, ",\"action\":\"cancel\"");
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("stop_subagent", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        pt_notice(a, RED, "%s", err[0] ? err : "cannot cancel turn");
    } else {
        free(data);
        pt_qfree(a);
        a->pt.cancelled = 1;
        term_status_set(a, "idle", NULL, NULL);
        flash_for(a, flash_msg ? flash_msg : "Cancelled turn", 1500);
    }
    ag_drain_push(a);
}

static void portal_cycle_model(app *a, int dir) {
    char copy[1024];
    const char *items[128];
    size_t count = pt_csv_split(a->pt.available_models, copy, sizeof copy, items, sizeof items / sizeof items[0]);
    const char *cur = a->pt.model[0] ? a->pt.model : "(default)";
    int at = -1;
    if (count == 0) {
        pt_notice(a, DIM, "model: %s (harness lists no selectable models)", cur);
        return;
    }
    if (count == 1 && strcmp(items[0], a->pt.model) == 0) {
        pt_notice(a, DIM, "model: %s (only one model available)", cur);
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (strcmp(items[i], a->pt.model) == 0) {
            at = (int)i;
            break;
        }
    }
    {
        size_t next = at < 0 ? (dir < 0 ? count - 1 : 0) : ((size_t)at + (dir < 0 ? count - 1 : 1)) % count;
        if (portal_configure(a, items[next], NULL, NULL) == 0) {
            pt_notice(a, DIM, "model: %s", a->pt.model[0] ? a->pt.model : items[next]);
        }
    }
}

static void portal_cycle_effort(app *a) {
    char copy[256];
    const char *items[64];
    size_t count = pt_csv_split(a->pt.available_efforts, copy, sizeof copy, items, sizeof items / sizeof items[0]);
    const char *cur = a->pt.effort[0] ? a->pt.effort : "default";
    int at = -1;
    if (count == 0) {
        pt_notice(a, DIM, "thinking: %s (harness lists no selectable levels)", cur);
        return;
    }
    if (count == 1 && strcmp(items[0], a->pt.effort) == 0) {
        pt_notice(a, DIM, "thinking: %s (only one level available)", cur);
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (strcmp(items[i], a->pt.effort) == 0) {
            at = (int)i;
            break;
        }
    }
    {
        size_t next = at < 0 ? 0 : ((size_t)at + 1) % count;
        if (portal_configure(a, NULL, items[next], NULL) == 0) {
            pt_notice(a, DIM, "thinking: %s", a->pt.effort[0] ? a->pt.effort : items[next]);
        }
    }
}

static int portal_handle_key(app *a, const tui_key *k) {
    char c = k->kind == TUI_KEY_CHAR && k->text[1] == '\0' ? k->text[0] : 0;
    int busy = strcmp(a->pt.state, "running") == 0 || strcmp(a->pt.state, "requires_action") == 0;
    if (k->mods == TUI_MOD_CTRL && strcmp(k->base, "b") == 0) {
        portal_close(a);
        return 1;
    }
    if (k->kind == TUI_KEY_CTRL_L) {
        portal_open_models(a);
        return 1;
    }
    if (k->kind == TUI_KEY_CTRL_P) {
        portal_cycle_model(a, 1);
        return 1;
    }
    if (k->kind == TUI_KEY_CTRL_P_BACK) {
        portal_cycle_model(a, -1);
        return 1;
    }
    if (k->kind == TUI_KEY_BACKTAB) {
        portal_cycle_effort(a);
        return 1;
    }
    if (k->kind == TUI_KEY_CTRL_S) {
        return 1;
    }
    if (strcmp(a->pt.state, "requires_action") == 0 && tui_editor_empty(a->ed) && (c == 'a' || c == 'A' || c == 'd')) {
        portal_decide_perm(a, c == 'a' ? "allow" : c == 'A' ? "allow_always" : "deny");
        return 1;
    }
    if (k->kind == TUI_KEY_CTRL_C) {
        if (busy) {
            portal_cancel_turn(a, "Cancelled turn (press ctrl+c again to quit)");
            a->ctrl_c_at = now_ms();
            return 1;
        }
        return 0; /* fall through to normal clear-draft / double-ctrl+c quit (never abort parent) */
    }
    if (k->kind == TUI_KEY_ESC) {
        const char *cur = tui_editor_text(a->ed);
        if (busy) {
            portal_cancel_turn(a, "Cancelled turn");
            return 1;
        }
        if (cur[strspn(cur, " \t\n")]) {
            long now = now_ms();
            if (a->esc_at && now - a->esc_at < 500) {
                a->esc_at = 0;
                clear_draft(a);
            } else {
                a->esc_at = now;
            }
            return 1;
        }
        if (a->pt.standalone) {
            flash_for(a, "ctrl+d twice to exit (or /back for pic)", 2000);
        } else {
            portal_close(a);
        }
        return 1;
    }
    return 0;
}

static int portal_configure(app *a, const char *model, const char *thinking, const char *perm_mode) {
    char err[PIC_ERR_CAP] = "";
    sqlite3_str *t;
    char *m, *data;
    if (portal_ensure_live(a) != 0) {
        return -1;
    }
    t = sqlite3_str_new(NULL);
    sqlite3_str_appendall(t, "\"subagentId\":");
    cl_quote_to(t, a->pt.id);
    if (model && *model) {
        sqlite3_str_appendall(t, ",\"model\":");
        cl_quote_to(t, model);
    }
    if (thinking && *thinking) {
        sqlite3_str_appendall(t, ",\"thinking\":");
        cl_quote_to(t, thinking);
    }
    if (perm_mode && *perm_mode) {
        sqlite3_str_appendall(t, ",\"permissionMode\":");
        cl_quote_to(t, perm_mode);
    }
    m = sqlite3_str_finish(t);
    data = m ? cl_ask("configure_subagent", m, err, sizeof err) : NULL;
    sqlite3_free(m);
    if (!data) {
        pt_notice(a, RED, "%s", err[0] ? err : "cannot reconfigure subagent");
        return -1;
    }
    {
        char *rmdl = cl_get(data, "$.model"), *reff = cl_get(data, "$.thinking"),
             *rpm = cl_get(data, "$.permissionMode"), *ravm = cl_get(data, "$.availableModels"),
             *rave = cl_get(data, "$.availableEfforts");
        if (rmdl && *rmdl) {
            ag_sanitize_impl(rmdl, a->pt.model, sizeof a->pt.model, sizeof a->pt.model - 1, 0);
        }
        if (reff && *reff) {
            ag_sanitize_impl(reff, a->pt.effort, sizeof a->pt.effort, sizeof a->pt.effort - 1, 0);
        }
        if (rpm && *rpm) {
            ag_sanitize_impl(rpm, a->pt.perm_mode, sizeof a->pt.perm_mode, sizeof a->pt.perm_mode - 1, 0);
        }
        if (ravm && *ravm) {
            ag_sanitize_impl(ravm, a->pt.available_models, sizeof a->pt.available_models,
                             sizeof a->pt.available_models - 1, 0);
        }
        if (rave && *rave) {
            ag_sanitize_impl(rave, a->pt.available_efforts, sizeof a->pt.available_efforts,
                             sizeof a->pt.available_efforts - 1, 0);
        }
        free(rmdl);
        free(reff);
        free(rpm);
        free(ravm);
        free(rave);
    }
    free(data);
    ag_drain_push(a);
    return 0;
}

static int pt_scan_tok(const char **pp, char *out, size_t cap, int *too_long) {
    const char *p = *pp, *start;
    size_t len;
    if (out && cap) {
        out[0] = '\0';
    }
    if (too_long) {
        *too_long = 0;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    len = (size_t)(p - start);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    *pp = p;
    if (len == 0) {
        return 0;
    }
    if (!out || len >= cap) {
        if (too_long) {
            *too_long = 1;
        }
        return -1;
    }
    memcpy(out, start, len);
    out[len] = '\0';
    return 1;
}

static void portal_submit(app *a, const char *msg, int interrupt, const tui_attachment *images, size_t nimages) {
    const char *p = msg ? msg : "";
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (!*p && nimages == 0) {
        return;
    }
    if (*p == '/' && nimages == 0) {
        char pcmd[32] = "";
        const char *rest = p;
        int cmd_long = 0;
        (void)pt_scan_tok(&rest, pcmd, sizeof pcmd, &cmd_long);
        if (cmd_long) {
            portal_send_prompt(a, p, interrupt, images, nimages);
            return;
        }
        if (strcmp(pcmd, "/back") == 0 || strcmp(pcmd, "/exit-portal") == 0) {
            portal_close(a);
            return;
        }
        if (strcmp(pcmd, "/quit") == 0 || strcmp(pcmd, "/exit") == 0) {
            a->quit = 1;
            return;
        }
        if (strcmp(pcmd, "/model") == 0) {
            char arg[160] = "";
            int too_long = 0;
            int got = pt_scan_tok(&rest, arg, sizeof arg, &too_long);
            if (too_long) {
                pt_notice(a, RED, "model name too long");
            } else if (got == 0) {
                portal_open_models(a);
            } else if (*rest) {
                pt_notice(a, DIM, "usage: /model [NAME]");
            } else if (portal_configure(a, arg, NULL, NULL) == 0) {
                pt_notice(a, DIM, "model: %s", a->pt.model[0] ? a->pt.model : arg);
            }
            return;
        }
        if (strcmp(pcmd, "/thinking") == 0) {
            char arg[64] = "";
            int too_long = 0;
            int got = pt_scan_tok(&rest, arg, sizeof arg, &too_long);
            if (too_long) {
                pt_notice(a, RED, "thinking level too long");
            } else if (got == 0) {
                const char *cur = a->pt.effort[0] ? a->pt.effort : "default";
                if (a->pt.available_efforts[0]) {
                    pt_notice(a, DIM, "thinking: %s \xc2\xb7 available: %s \xe2\x80\x94 /thinking LEVEL", cur,
                              a->pt.available_efforts);
                } else {
                    pt_notice(a, DIM, "thinking: %s (harness lists no selectable levels)", cur);
                }
            } else if (*rest) {
                pt_notice(a, DIM, "usage: /thinking [LEVEL]");
            } else if (portal_configure(a, NULL, arg, NULL) == 0) {
                pt_notice(a, DIM, "thinking: %s", a->pt.effort[0] ? a->pt.effort : arg);
            }
            return;
        }
        if (strcmp(pcmd, "/permissions") == 0) {
            char arg[32] = "";
            int too_long = 0;
            int got = pt_scan_tok(&rest, arg, sizeof arg, &too_long);
            if (too_long) {
                pt_notice(a, RED, "/permissions takes allow, ask-user, ask-edits, or read-only");
            } else if (got == 0) {
                pt_notice(a, DIM, "permissions: %s \xe2\x80\x94 /permissions allow|ask-user|ask-edits|read-only",
                          a->pt.perm_mode[0] ? a->pt.perm_mode : "allow");
            } else if (*rest) {
                pt_notice(a, DIM, "usage: /permissions [allow|ask-user|ask-edits|read-only]");
            } else {
                const char *mapped = pt_map_perm(arg);
                if (!mapped) {
                    pt_notice(a, RED, "/permissions takes allow, ask-user, ask-edits, or read-only");
                } else if (portal_configure(a, NULL, NULL, mapped) == 0) {
                    pt_notice(a, DIM, "permissions: %s", a->pt.perm_mode[0] ? a->pt.perm_mode : mapped);
                }
            }
            return;
        }
        if (strcmp(pcmd, "/allow") == 0) {
            portal_decide_perm(a, "allow");
            return;
        }
        if (strcmp(pcmd, "/allow-always") == 0) {
            portal_decide_perm(a, "allow_always");
            return;
        }
        if (strcmp(pcmd, "/deny") == 0) {
            portal_decide_perm(a, "deny");
            return;
        }
        if (strcmp(pcmd, "/interrupt") == 0 || strcmp(pcmd, "/steer") == 0) {
            if (*rest) {
                portal_send_prompt(a, rest, 1, NULL, 0);
            } else {
                pt_notice(a, DIM, "usage: %s MESSAGE", pcmd);
            }
            return;
        }
        if (strcmp(pcmd, "/help") == 0) {
            char selk[48] = "alt+p", cyck[48] = "ctrl+p", thk[48] = "shift+tab";
            char mhint[128] = "", thint[96] = "", hbuf[1024];
            if (a->km) {
                char tmp[160];
                tui_keymap_keys(a->km, (size_t)tui_keymap_find("app.model.select"), tmp, sizeof tmp);
                tmp[strcspn(tmp, ",")] = '\0';
                (void)snprintf(selk, sizeof selk, "%s", tmp);
                tui_keymap_keys(a->km, (size_t)tui_keymap_find("app.model.cycleForward"), tmp, sizeof tmp);
                tmp[strcspn(tmp, ",")] = '\0';
                (void)snprintf(cyck, sizeof cyck, "%s", tmp);
                tui_keymap_keys(a->km, (size_t)tui_keymap_find("app.thinking.cycle"), tmp, sizeof tmp);
                tmp[strcspn(tmp, ",")] = '\0';
                (void)snprintf(thk, sizeof thk, "%s", tmp);
            }
            if (selk[0] && cyck[0]) {
                (void)snprintf(mhint, sizeof mhint, " (%s, %s to cycle)", selk, cyck);
            } else if (selk[0]) {
                (void)snprintf(mhint, sizeof mhint, " (%s)", selk);
            } else if (cyck[0]) {
                (void)snprintf(mhint, sizeof mhint, " (%s to cycle)", cyck);
            }
            if (thk[0]) {
                (void)snprintf(thint, sizeof thint, " (%s to cycle)", thk);
            }
            (void)snprintf(
                hbuf, sizeof hbuf,
                "Portal Mode commands:\n"
                "  /model [NAME]        open model picker or switch model%s\n"
                "  /thinking [LEVEL]    show or switch thinking effort%s\n"
                "  /permissions [MODE]  show or switch permission mode (allow, ask-user, ask-edits, read-only)\n"
                "  /interrupt MSG       cancel current turn and send MSG now (alt+enter)\n"
                "  /cancel, /stop       cancel the running turn (esc)\n"
                "  /agents              open the subagents panel\n"
                "  /portal [TARGET]     switch to another subagent or harness\n"
                "  /resume [ID]         resume another conversation or portal\n"
                "  /restart             restart pic and resume this portal\n"
                "  /back                return to parent conversation (ctrl+b)\n"
                "  /auth, /settings     open Auth or Settings panel\n"
                "  /copy, /hotkeys      copy last reply or show keyboard shortcuts\n"
                "  /quit                quit pic",
                mhint, thint);
            pt_commit_text(a, DIM, hbuf);
            return;
        }
        if (strcmp(pcmd, "/cancel") == 0 || strcmp(pcmd, "/stop") == 0) {
            if (strcmp(a->pt.state, "running") == 0 || strcmp(a->pt.state, "requires_action") == 0) {
                portal_cancel_turn(a, "Cancelled turn");
            } else {
                pt_notice(a, DIM, "nothing running");
            }
            return;
        }
        if (strcmp(pcmd, "/auth") == 0 || strcmp(pcmd, "/key") == 0) {
            au_open(a, NULL);
            return;
        }
        if (strcmp(pcmd, "/agents") == 0) {
            ag_command(a, rest);
            return;
        }
        if (strcmp(pcmd, "/portal") == 0) {
            portal_command(a, rest);
            return;
        }
        if (strcmp(pcmd, "/resume") == 0) {
            portal_close(a);
            if (*rest) {
                resume_word(a, rest);
            } else {
                open_picker(a);
            }
            return;
        }
        if (strcmp(pcmd, "/restart") == 0) {
            up_restart_ask(a);
            return;
        }
        if (strcmp(pcmd, "/settings") == 0 || strcmp(pcmd, "/config") == 0) {
            stg_open(a, NULL);
            return;
        }
        if (strcmp(pcmd, "/copy") == 0) {
            copy_last(a);
            return;
        }
        if (strcmp(pcmd, "/hotkeys") == 0) {
            char *hk = a->km ? tui_keymap_hotkeys(a->km) : NULL;
            pt_commit_text(a, DIM, hk ? hk : "ctrl+b / /back: return \xc2\xb7 esc: cancel/back \xc2\xb7 alt+enter: interrupt");
            free(hk);
            return;
        }
    }
    portal_send_prompt(a, p, interrupt, images, nimages);
}

static int ag_harness_known(const char *name) {
    char *data, *found;
    if (!name || !*name) {
        return 0;
    }
    if (strcmp(name, "pic") == 0) {
        return 1;
    }
    data = cl_ask("get_harnesses", "", NULL, 0);
    if (!data) {
        return 0;
    }
    found = cl_sql("SELECT 1 FROM json_each(?1, '$.harnesses') WHERE json_extract(value,'$.name') = ?2 LIMIT 1", data, name);
    free(data);
    if (found) {
        free(found);
        return 1;
    }
    return 0;
}

static void portal_command(app *a, const char *arg) {
    const char *p = arg ? arg : "";
    char target[65] = "";
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (!*p) {
        if (a->ag.hud_n == 1) {
            char sid[65];
            (void)snprintf(sid, sizeof sid, "%s", a->ag.hud[0].id);
            (void)portal_open(a, sid, 0);
        } else {
            ag_open(a);
        }
        return;
    }
    ag_scan_tok(&p, target, sizeof target);
    char mode_tok[32] = "";
    if (*p) {
        ag_scan_tok(&p, mode_tok, sizeof mode_tok);
    }
    if (*p || (mode_tok[0] && !pt_map_perm(mode_tok))) {
        if (a->pt.on) {
            pt_notice(a, DIM, "usage: /portal [SLUG|HARNESS [allow|ask-user|read-only]]");
        } else {
            notice(a, DIM, "usage: /portal [SLUG|HARNESS [allow|ask-user|read-only]]");
        }
        return;
    }
    /* A known harness name always spawns a fresh interactive portal; otherwise a lone historical
     * <harness>/<slug> row in pic_subagent would hijack /portal HARNESS by prefix match. */
    if (ag_harness_known(target)) {
        (void)portal_spawn_and_open(a, target, mode_tok[0] ? mode_tok : NULL, 0);
        return;
    }
    /* Otherwise try opening (and resuming) an existing subagent by exact id, unique suffix, or unique prefix. */
    {
        char err[PIC_ERR_CAP] = "";
        if (!mode_tok[0] && portal_open_ex(a, target, 0, 0, 0, 1, err, sizeof err) == 0) {
            return;
        }
        if (a->pt.on) {
            pt_notice(a, RED, "%s", err[0] ? err : "no subagent or harness with that name");
        } else {
            notice(a, RED, "no subagent or harness matching '%s' (use /agents or pic harnesses)", target);
        }
    }
}

typedef struct {
    const char *skip;
    char best[PIC_CRED_LABEL_CAP];
    long long best_rank;
    long long now;
} kp_pick;

/* The key the prompt offers instead: another of the provider's, the one whose request was
 * answered last first, then one a check said valid, then one never checked; never one whose
 * last request failed (refused, no credit, limited still). The first in the store's order
 * wins a tie. */
static int kp_pick_entry(void *ctx, const pic_cred_entry *e) {
    kp_pick *k = ctx;
    pic_key_health h;
    long long rank;
    if (strcmp(e->label, k->skip) == 0) {
        return 0;
    }
    (void)pic_cred_health_of(e->name, &h);
    if (pic_cred_key_bad(&h, k->now)) {
        return 0;
    }
    rank = h.answered_ms > 0 ? 2 + h.answered_ms : h.state == PIC_KEY_OK ? 1 : 0;
    if (!k->best[0] || rank > k->best_rank) {
        (void)snprintf(k->best, sizeof k->best, "%s", e->label);
        k->best_rank = rank;
    }
    return 0;
}

/* w (wait and continue) is offered only when the limit lifts within this long. */
#define KP_WAIT_MAX_MS (30LL * 60 * 1000)

/* The swap prompt, in place: the request stays unfinished until a choice. */
static void kp_show(app *a) {
    pic_model m;
    pic_key_health h;
    kp_pick pick;
    char head[320], line[400], cost[160] = "";
    const char *offers;
    long long now = key_wall_ms();
    a->kp.pending = 0;
    a->kp.on = 1;
    (void)snprintf(a->unfinished, sizeof a->unfinished, "%s", a->kp.request);
    (void)snprintf(a->unfinished_model, sizeof a->unfinished_model, "%s", a->model);
    memset(&pick, 0, sizeof pick);
    pick.skip = a->kp.label;
    pick.now = now;
    if (key_provider_model(a->kp.provider, &m) == 0) {
        (void)pic_cred_entries(a->kp.provider, m.key_env, m.key_literal, kp_pick_entry, &pick);
        if (a->context > 0) { /* another key may not share the prompt cache: the conversation goes again, uncached */
            char toks[24];
            tui_fmt_tokens(a->context, toks, sizeof toks);
            (void)snprintf(cost, sizeof cost, "  (re-sends %s tokens uncached, about $%.2f)", toks,
                           (double)a->context * m.price.base.input / 1e6);
        }
    }
    (void)snprintf(a->kp.other, sizeof a->kp.other, "%s", pick.best);
    offers = pic_cred_key_offers((pic_key_state)a->kp.state, pick.best[0] != '\0');
    (void)snprintf(a->kp.offers, sizeof a->kp.offers, "%s", offers);
    if (a->kp.until > now + KP_WAIT_MAX_MS) { /* a limit days away: no w, say when the key is back */
        char *w = strchr(a->kp.offers, 'w');
        if (w) {
            memmove(w, w + 1, strlen(w));
        }
        offers = a->kp.offers;
    }
    memset(&h, 0, sizeof h);
    h.state = (pic_key_state)a->kp.state;
    h.status = a->kp.status;
    h.until_ms = a->kp.until;
    pic_cred_key_headline(a->kp.provider, a->kp.label, &h, now, head, sizeof head);
    notice(a, YELLOW, "%s", head);
    if (a->kp.state == PIC_KEY_CREDIT) { /* one choice a line, with the cost */
        for (const char *o = offers; *o; o++) {
            if (*o == 's') {
                notice(a, YELLOW, "  s  retry with \"%s\"%s", pick.best, cost);
            } else if (*o == 'm') {
                notice(a, YELLOW, "  m  another model");
            }
        }
        notice(a, YELLOW, "  esc  stop");
        notice(a, DIM, "  or /login to add another key; Enter then tries again");
    } else {
        size_t n = 0;
        line[0] = '\0';
        for (const char *o = offers; *o; o++) {
            n += (size_t)snprintf(line + n, sizeof line - n, "%s",
                                  *o == 's'   ? (a->kp.state == PIC_KEY_INVALID ? "  s  use \"" : "  s  switch key")
                                  : *o == 'm' ? "  m  another model"
                                  : *o == 'w' ? "  w  wait and continue"
                                              : "  l  log in again");
            if (*o == 's' && a->kp.state == PIC_KEY_INVALID) {
                n += (size_t)snprintf(line + n, sizeof line - n, "%s\"", pick.best);
            }
            if (n >= sizeof line) {
                n = sizeof line - 1;
            }
            n += (size_t)snprintf(line + n, sizeof line - n, " ");
        }
        (void)snprintf(line + n, sizeof line - n, "  esc  stop");
        notice(a, YELLOW, "%s", line);
        if (a->kp.state == PIC_KEY_LIMITED && a->kp.until > now + KP_WAIT_MAX_MS) {
            char back[32];
            time_t t = (time_t)(a->kp.until / 1000);
            time_t today = (time_t)(now / 1000);
            struct tm tm, tn;
            (void)localtime_r(&t, &tm);
            (void)localtime_r(&today, &tn);
            (void)strftime(back, sizeof back, tm.tm_year == tn.tm_year && tm.tm_yday == tn.tm_yday ? "at %H:%M" : "%Y-%m-%d", &tm);
            notice(a, DIM, "  this key is back %s; waiting that long is not offered", back);
        }
        if (!strchr(offers, 'm')) {
            notice(a, DIM, "  or /model to pick another model: your message goes back in the editor for it");
        }
        if (strchr(offers, 's') && cost[0]) {
            notice(a, DIM, "  another key%s", cost);
        }
    }
    a->key_seg_at = 0;
}

/* A choice at the swap prompt. 1 when the key was one. */
static int kp_key(app *a, const tui_key *k) {
    char c = k->kind == TUI_KEY_CHAR && k->text[1] == '\0' ? k->text[0] : 0;
    if (k->kind == TUI_KEY_ESC) {
        a->kp.on = 0;
        a->kp.wait_until = 0;
        (void)drop_unfinished(a);
        return 1;
    }
    if (k->kind == TUI_KEY_ENTER) { /* the same key again */
        a->kp.on = 0;
        a->kp.wait_until = 0;
        resume_unfinished(a);
        return 1;
    }
    if (!c || !strchr(a->kp.offers, c) || a->kp.wait_until) {
        return 0;
    }
    if (c == 's') {
        pic_model m;
        char err[256];
        if (key_provider_model(a->kp.provider, &m) != 0 ||
            pic_cred_use(a->kp.provider, a->kp.other, m.key_env, m.key_literal, err, sizeof err) != 0) {
            notice(a, RED, "pic: %s", err);
            return 1;
        }
        key_run_replace(a, a->kp.provider, a->kp.other);
        notice(a, DIM, "Requests to %s use the key \"%s\" now.", a->kp.provider, a->kp.other);
        a->kp.on = 0;
        a->key_seg_at = 0;
        resume_unfinished(a);
    } else if (c == 'm') {
        a->kp.on = 0;
        a->kp_model = 1;
        notice(a, DIM, "Choose a model: your message goes back in the editor for it.");
        open_models(a, NULL);
    } else if (c == 'w') {
        char until[48];
        a->kp.wait_until = a->kp.until > key_wall_ms() ? a->kp.until : key_wall_ms();
        pic_cred_key_until(a->kp.wait_until, key_wall_ms(), until, sizeof until);
        notice(a, DIM, "Waiting until %s, then the request goes on; Esc stops it.", until);
    } else if (c == 'l') {
        char provider[PIC_CRED_PROVIDER_CAP];
        (void)snprintf(provider, sizeof provider, "%s", a->kp.provider);
        a->kp.on = 0;
        notice(a, DIM, "Once you have logged in, Enter retries the request; Esc drops it.");
        if (strcmp(a->kp.label, "env") != 0 && strcmp(a->kp.label, "file") != 0 && strcmp(a->kp.label, "default") != 0) {
            login_begin(a, provider, 0); /* a named key: stored again under its label */
            (void)snprintf(a->lg_label, sizeof a->lg_label, "%s", a->kp.label);
        } else if (pic_cred_oauth_label(provider)) {
            login_open(a, provider, "Signing in stores the subscription's tokens, sealed, in ~/.pic/pic.sqlite.");
        } else {
            login_begin(a, provider, 0);
        }
    }
    return 1;
}

/* w: the limit has lifted, so the request goes on. */
static void kp_tick(app *a) {
    if (a->kp.on && a->kp.wait_until && key_wall_ms() >= a->kp.wait_until && !a->working) {
        a->kp.on = 0;
        a->kp.wait_until = 0;
        resume_unfinished(a);
    }
}

/* The method for PROVIDER: its subscription sign-in, when it has one, or an API key. */
static void login_open(app *a, const char *provider, const char *why) {
    const char *label = pic_cred_oauth_label(provider);
    char title[160];
    (void)snprintf(title, sizeof title, "Log in to %s  (up/down \xc2\xb7 enter: choose \xc2\xb7 esc)", provider);
    ov_open(a, OV_LOGIN, title, why);
    if (label) {
        ov_add(a, label, "oauth", 0);
    }
    ov_add(a, "Paste an API key", "api_key", 0);
    ov_refilter(a);
    a->ov_data = strdup(provider);
}

static void login_drop_pending(app *a) {
    for (size_t i = 0; i < a->lg_pending_n; i++) {
        free(a->lg_pending_img[i].data);
    }
    free(a->lg_pending_img);
    free(a->lg_pending);
    a->lg_pending = NULL;
    a->lg_pending_img = NULL;
    a->lg_pending_n = 0;
    a->lg_request = 0;
}

static void login_end(app *a) {
    login_drop_pending(a);
    pic_cred_wipe(a->lg_field, sizeof a->lg_field);
    pic_cred_wipe(a->lg_key, sizeof a->lg_key);
    pic_cred_wipe(a->lg_pass, sizeof a->lg_pass);
    a->lg_len = 0;
    a->lg = LG_NONE;
    a->lg_mcp = 0;
    a->lg_mcp_nobrowser = 0;
    a->lg_url[0] = a->lg_code[0] = a->lg_msg[0] = a->lg_err[0] = '\0';
    a->lg_label[0] = '\0';
    a->lg_cancel_ms = 0;
}

/* The passphrase typed into the field, as the platform's secret source for
 * one unlock (the host's would ask on the terminal under the interface). */
static const char *lg_secret_text;
static const pic_platform *lg_was;

static int login_secret(const pic_secret_ask *ask, unsigned char *buf, size_t cap, size_t *len, int *how, char *err,
                        size_t errcap) {
    size_t n = lg_secret_text ? strlen(lg_secret_text) : 0;
    if (strcmp(ask->source, "passphrase") != 0) { /* a kept key: the platform's own source */
        return lg_was->secret_key(ask, buf, cap, len, how, err, errcap);
    }
    if (n == 0 || n > cap) {
        (void)snprintf(err, errcap, "the passphrase is empty or too long");
        return -1;
    }
    memcpy(buf, lg_secret_text, n);
    *len = n;
    *how = PIC_SECRET_TYPED;
    return 0;
}

static int login_unlock(const char *pass, char *err, size_t errcap) {
    static pic_platform p;
    const pic_platform *was = pic_platform_get();
    int rc;
    p = *was;
    lg_was = was;
    p.secret_key = login_secret;
    lg_secret_text = pass;
    pic_platform_set(&p);
    rc = pic_cred_prepare(err, errcap);
    pic_platform_set(was);
    lg_secret_text = NULL;
    return rc;
}

static void login_save_key(app *a) {
    pic_model m;
    char err[256] = "";
    int ok = login_provider(a, a->lg_provider, &m) == 0,
        rc = ok ? pic_cred_login_as(a->lg_provider, a->lg_label[0] ? a->lg_label : NULL, a->lg_key, err, sizeof err) : -1;
    char provider[64], label[PIC_CRED_LABEL_CAP];
    (void)snprintf(provider, sizeof provider, "%s", a->lg_provider);
    (void)snprintf(label, sizeof label, "%s", a->lg_label);
    login_end(a);
    draw(a); /* the panel goes before the notice is added, so no frame repaints it */
    if (ok && rc != 0) {
        notice(a, RED, "pic: %s", err);
    } else if (ok && m.key_env[0] && getenv(m.key_env) && *getenv(m.key_env)) {
        notice(a, DIM, "Saved the API key for %s, sealed, in ~/.pic/pic.sqlite; %s is also set, and the stored key is used.",
               provider, m.key_env);
    } else if (ok) {
        notice(a, DIM, "Saved the API key for %s, sealed, in ~/.pic/pic.sqlite.", provider);
    }
    if (ok && rc == 0) {
        saved_check(a, provider, label);
    }
}

static void login_start(app *a) {
    const char *args[6];
    int n = 0;
    if (a->lg_mcp) {
        args[n++] = "mcp";
        args[n++] = "login";
        args[n++] = a->lg_provider;
        args[n++] = "--pipe";
        if (a->lg_mcp_nobrowser) {
            args[n++] = "--no-browser";
        }
        args[n] = NULL;
    } else {
        args[n++] = "auth";
        args[n++] = "login";
        args[n++] = a->lg_provider;
        args[n++] = "--pipe";
        args[n] = NULL;
    }
    if (spawn_in(a, &a->lg_child, args, 1) != 0) {
        notice(a, RED, "pic: could not start the sign-in");
        login_end(a);
        return;
    }
    a->lg = LG_WAIT;
    (void)snprintf(a->lg_msg, sizeof a->lg_msg, "Starting the sign-in\xe2\x80\xa6");
}

/* The store's passphrase when it is still locked (or new), then STEP. */
static void login_store_then(app *a, int key_step) {
    char err[256] = "";
    int st = pic_cred_state(), q = st == PIC_CRED_OPEN ? 0 : pic_cred_quiet(err, sizeof err);
    if (q < 0) {
        login_end(a);
        draw(a);
        notice(a, RED, "pic: %s", err);
        return;
    }
    if (q == 0) {
        if (key_step) {
            login_save_key(a);
        } else {
            login_start(a);
        }
        return;
    }
    a->lg = st == PIC_CRED_NEW ? LG_PASS_NEW : LG_PASS;
}

/* Starts METHOD (OAUTH: the sign-in, else a key) for PROVIDER. */
static void login_begin(app *a, const char *provider, int oauth) {
    pic_model m;
    if (login_provider(a, provider, &m) != 0) {
        return;
    }
    login_end(a);
    (void)snprintf(a->lg_provider, sizeof a->lg_provider, "%s", provider);
    a->lg_oauth = oauth;
    if (oauth) {
        login_store_then(a, 0);
    } else {
        a->lg = LG_KEY;
    }
}

static void login_hold(app *a, const char *provider, int after, const char *msg, const tui_attachment *images,
                       size_t nimages) {
    login_end(a);
    (void)snprintf(a->lg_provider, sizeof a->lg_provider, "%s", provider);
    a->lg_request = 1;
    a->lg_after = after;
    a->lg_pending = strdup(msg);
    if (nimages && (a->lg_pending_img = calloc(nimages, sizeof *a->lg_pending_img))) {
        for (size_t i = 0; i < nimages; i++) {
            if ((a->lg_pending_img[i].data = malloc(images[i].len ? images[i].len : 1))) {
                memcpy(a->lg_pending_img[i].data, images[i].data, images[i].len);
                a->lg_pending_img[i].len = images[i].len;
                a->lg_pending_n++;
            }
        }
    }
    a->lg = LG_PASS;
}

/* Esc or Ctrl-C: back to the editor. A running sign-in is asked to stop (it
 * closes its listener and exits); a stubborn one is killed after 3 s. */
static void login_cancel(app *a) {
    if (a->lg == LG_WAIT) {
        if (!a->lg_cancel_ms) {
            (void)kill(a->lg_child.pid, SIGTERM);
            a->lg_cancel_ms = now_ms();
            (void)snprintf(a->lg_msg, sizeof a->lg_msg, "Cancelling\xe2\x80\xa6");
        }
        return;
    }
    if (a->lg_request) { /* a held message goes back to the editor */
        if (a->lg_after == AFTER_ENDPOINT) {
            pic_cred_wipe(a->ep_key, sizeof a->ep_key);
        }
        if (a->lg_pending && a->lg_after == AFTER_SEND) {
            tui_editor_set(a->ed, a->lg_pending);
        }
        login_end(a);
        draw(a);
        notice(a, DIM, a->lg_after == AFTER_SEND ? "The store stays locked; the message is back in the editor."
                                                  : "The store stays locked.");
        return;
    }
    login_end(a);
    draw(a);
    notice(a, DIM, "Login cancelled.");
}

static void login_clear_field(app *a) {
    pic_cred_wipe(a->lg_field, sizeof a->lg_field);
    a->lg_len = 0;
}

static void login_unlocked(app *a);
static void login_wait_submit(app *a);

static void login_submit(app *a) {
    char err[512] = "";
    a->lg_field[a->lg_len] = '\0';
    a->lg_err[0] = '\0';
    switch (a->lg) {
    case LG_KEY:
        a->lg_len = pic_cred_trim(a->lg_field, a->lg_field, sizeof a->lg_field);
        if (pic_cred_check("the key", a->lg_field, err, sizeof err) != 0) {
            (void)snprintf(a->lg_err, sizeof a->lg_err, "%s", err);
            return;
        }
        if (pic_cred_shape("the key", a->lg_field, err, sizeof err) != 0) {
            unsigned h = 5381;
            for (const char *c = a->lg_field; *c; c++) {
                h = h * 33 + (unsigned char)*c;
            }
            if (!h) {
                h = 1;
            }
            if (a->lg_shape_hash != h) { /* once: Enter again saves it anyway */
                a->lg_shape_hash = h;
                (void)snprintf(a->lg_err, sizeof a->lg_err, "%s; Enter again saves it anyway", err);
                return;
            }
        }
        a->lg_shape_hash = 0;
        memcpy(a->lg_key, a->lg_field, a->lg_len + 1);
        login_clear_field(a);
        login_store_then(a, 1);
        return;
    case LG_PASS_NEW:
        if (!a->lg_len) {
            (void)snprintf(a->lg_err, sizeof a->lg_err, "the passphrase is empty");
            return;
        }
        memcpy(a->lg_pass, a->lg_field, a->lg_len + 1);
        login_clear_field(a);
        a->lg = LG_PASS_AGAIN;
        return;
    case LG_PASS_AGAIN:
        if (strcmp(a->lg_field, a->lg_pass) != 0) {
            (void)snprintf(a->lg_err, sizeof a->lg_err, "the two passphrases differ; type a new one");
            login_clear_field(a);
            pic_cred_wipe(a->lg_pass, sizeof a->lg_pass);
            a->lg = LG_PASS_NEW;
            return;
        }
        /* fall through - make the store with it */
    case LG_PASS:
        if (login_unlock(a->lg_field, err, sizeof err) != 0) {
            (void)snprintf(a->lg_err, sizeof a->lg_err, "%s", err);
            login_clear_field(a);
            if (a->lg == LG_PASS_AGAIN) {
                a->lg = LG_PASS_NEW;
            }
            return;
        }
        login_clear_field(a);
        pic_cred_wipe(a->lg_pass, sizeof a->lg_pass);
        if (pic_cred_offer_due()) { /* once: stop asking for it? */
            a->lg = LG_OFFER;
            return;
        }
        login_unlocked(a);
        return;
    case LG_OFFER:
        return;
    case LG_WAIT: /* a pasted redirect, for the child to check */
        login_wait_submit(a);
        return;
    default:
        return;
    }
}

/* The store just opened: what waited for it goes on. */
static void login_unlocked(app *a) {
    if (a->lg_request) { /* the held request goes now */
        int after = a->lg_after;
        char *msg = a->lg_pending;
        tui_attachment *img = a->lg_pending_img;
        size_t n = a->lg_pending_n;
        a->lg_pending = NULL;
        a->lg_pending_img = NULL;
        a->lg_pending_n = 0;
        login_end(a);
        draw(a);
        if (after == AFTER_RESUME) {
            resume_unfinished(a);
        } else if (after == AFTER_RC) {
            rc_after_unlock(a);
        } else if (after == AFTER_COMPACT) {
            compact_start(a, msg ? msg : "");
        } else if (after == AFTER_ENDPOINT) {
            ep_save(a);
        } else if (msg) {
            start_request(a, msg, img, n);
        }
        for (size_t i = 0; i < n; i++) {
            free(img[i].data);
        }
        free(img);
        free(msg);
    } else if (a->lg_oauth) {
        login_start(a);
    } else {
        login_save_key(a);
    }
}

/* A pasted redirect, for the sign-in child to check. */
static void login_wait_submit(app *a) {
    if (a->lg_len && a->lg_child.in >= 0) {
        a->lg_field[a->lg_len++] = '\n';
        if (write(a->lg_child.in, a->lg_field, a->lg_len) == (ssize_t)a->lg_len) {
            (void)snprintf(a->lg_msg, sizeof a->lg_msg, "Checking the pasted address\xe2\x80\xa6");
        }
    }
    login_clear_field(a);
}

/* The answer to "Stop asking for this passphrase?": y moves the key off it; anything else is a
 * no, remembered. Then what waited for the store goes on. */
static void login_offer_answer(app *a, int yes) {
    char err[512] = "", source[32] = "";
    int skipped = 0, rc = 0;
    pic_cred_offer_answer(yes);
    if (yes) {
        rc = pic_cred_rekey(NULL, source, sizeof source, &skipped, err, sizeof err);
    }
    a->lg = LG_PASS;
    login_unlocked(a);
    if (yes && rc < 0) {
        notice(a, RED, "pic: the key stays behind the passphrase: %s", err);
    } else if (yes) {
        notice(a, DIM, "The credential store's key is now in %s; pic auth rekey passphrase goes back.",
               pic_host_where(source));
    }
}

static void login_type(app *a, const char *s, size_t n) {
    for (size_t i = 0; i < n && a->lg_len + 2 < sizeof a->lg_field; i++) {
        if ((unsigned char)s[i] >= 0x20 && s[i] != 0x7f) { /* a paste's newlines and controls are dropped */
            a->lg_field[a->lg_len++] = s[i];
        }
    }
    a->lg_err[0] = '\0';
}

static void login_key_in(app *a, const tui_key *k) {
    if (a->lg == LG_OFFER) {
        login_offer_answer(a, k->kind == TUI_KEY_CHAR && (k->text[0] == 'y' || k->text[0] == 'Y'));
        return;
    }
    switch (k->kind) {
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C:
        login_cancel(a);
        break;
    case TUI_KEY_ENTER:
        login_submit(a);
        break;
    case TUI_KEY_BACKSPACE:
        while (a->lg_len > 0 && ((unsigned char)a->lg_field[a->lg_len - 1] & 0xC0) == 0x80) {
            a->lg_len--;
        }
        if (a->lg_len > 0) {
            a->lg_len--;
        }
        break;
    case TUI_KEY_CHAR:
        login_type(a, k->text, strlen(k->text));
        break;
    case TUI_KEY_PASTE:
        if (k->paste) {
            login_type(a, k->paste, k->paste_len);
        }
        break;
    default:
        break;
    }
}

/* The running sign-in's lines and, once it has ended, its result in place. */
static void login_pump(app *a) {
    app_child *c = &a->lg_child;
    int done = drain(c), status = 0;
    char *nl;
    while (c->outbuf.buf && (nl = memchr(c->outbuf.buf, '\n', c->outbuf.len))) {
        size_t used = (size_t)(nl - c->outbuf.buf) + 1;
        *nl = '\0';
        if (c->outbuf.buf[0] == '{') {
            char *type = jget(a, c->outbuf.buf, "$.type");
            if (type && strcmp(type, "auth_url") == 0) {
                char *url = jget(a, c->outbuf.buf, "$.url");
                (void)snprintf(a->lg_url, sizeof a->lg_url, "%s", url ? url : "");
                (void)snprintf(a->lg_msg, sizeof a->lg_msg, "Waiting for the browser\xe2\x80\xa6");
                free(url);
            } else if (type && strcmp(type, "device_code") == 0) {
                char *uri = jget(a, c->outbuf.buf, "$.uri"), *code = jget(a, c->outbuf.buf, "$.code");
                (void)snprintf(a->lg_url, sizeof a->lg_url, "%s", uri ? uri : "");
                (void)snprintf(a->lg_code, sizeof a->lg_code, "%s", code ? code : "");
                (void)snprintf(a->lg_msg, sizeof a->lg_msg, "Waiting for the code to be entered\xe2\x80\xa6");
                free(uri);
                free(code);
            } else if (type && strcmp(type, "progress") == 0) {
                char *m = jget(a, c->outbuf.buf, "$.message");
                (void)snprintf(a->lg_msg, sizeof a->lg_msg, "%s", m ? m : "");
                free(m);
            }
            free(type);
        }
        memmove(c->outbuf.buf, c->outbuf.buf + used, c->outbuf.len - used + 1);
        c->outbuf.len -= used;
    }
    if (a->lg_cancel_ms > 0 && now_ms() - a->lg_cancel_ms > 3000) {
        (void)kill(c->pid, SIGKILL);
        a->lg_cancel_ms = -1;
    }
    if (!done) {
        return;
    }
    while (waitpid(c->pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (c->in >= 0) {
        close(c->in);
        c->in = -1;
    }
    a->lg = LG_NONE;
    draw(a); /* the panel goes before the notice is added, so no frame repaints it */
    if (a->lg_cancel_ms) {
        notice(a, DIM, "Sign-in cancelled.");
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        if (a->lg_mcp) {
            notice(a, DIM, "Signed in to MCP server %s. Its tools reach requests from the next one.", a->lg_provider);
        } else {
            notice(a, DIM, "Signed in to %s (%s), sealed in ~/.pic/pic.sqlite.", a->lg_provider,
                   pic_cred_oauth_label(a->lg_provider));
        }
    } else {
        char *e = c->errbuf.buf ? c->errbuf.buf : "", *last = e;
        for (char *p = e; *p; p++) { /* the last line it wrote */
            if (*p == '\n' && p[1]) {
                last = p + 1;
            }
        }
        if (strncmp(last, "pic: ", 5) == 0) {
            last += 5;
        }
        notice(a, RED, "Sign-in failed: %.*s", (int)strcspn(last, "\n"), *last ? last : "the sign-in ended");
    }
    free(c->outbuf.buf);
    free(c->errbuf.buf);
    memset(c, 0, sizeof *c);
    c->in = c->out = c->err = -1;
    login_end(a);
}

static void login_lines(app *a, tui_lines *tail) {
    char line[2400];
    const char *label = pic_cred_oauth_label(a->lg_provider);
    int w = a->cols > 8 ? a->cols - 2 : 8;
    if (a->lg == LG_WAIT) {
        if (a->lg_mcp) {
            (void)snprintf(line, sizeof line, "Sign in to MCP server %s  (esc: cancel)", a->lg_provider);
        } else {
            (void)snprintf(line, sizeof line, "%s for %s  (esc: cancel)", label ? label : "Sign in", a->lg_provider);
        }
        add_fit(tail, BOLD, line, a->cols);
        if (a->lg_code[0]) {
            (void)snprintf(line, sizeof line, "Open the page below and enter the code %s", a->lg_code);
            add_fit(tail, "", line, a->cols);
        } else if (a->lg_url[0]) {
            add_fit(tail, "", "Open this URL to sign in (the browser should have opened it):", a->cols);
        }
        for (size_t at = 0, n = strlen(a->lg_url); at < n; at += (size_t)w) { /* the whole address, wrapped */
            (void)snprintf(line, sizeof line, "  %.*s", w, a->lg_url + at);
            add_fit(tail, CYAN, line, a->cols);
        }
        add_fit(tail, DIM, a->lg_msg, a->cols);
        add_fit(tail, DIM, "If the browser cannot reach this machine, paste the address it ends on and press enter:", a->cols);
        { /* the address up to its query: the code after it stays off the screen */
            const char *q = memchr(a->lg_field, '?', a->lg_len);
            int shown = q ? (int)(q - a->lg_field) : (int)a->lg_len;
            (void)snprintf(line, sizeof line, "> %.*s%s", shown, a->lg_field, q ? "?\xe2\x80\xa6" : "");
        }
        add_fit(tail, "", line, a->cols);
        return;
    }
    if (a->lg == LG_OFFER) {
        add_fit(tail, BOLD, "pic's credential store", a->cols);
        (void)snprintf(line, sizeof line, "Stop asking for this passphrase? pic can keep the key in %s. [y/N]",
                       pic_host_where(NULL));
        add_fit(tail, "", line, a->cols);
        add_fit(tail, DIM, "y: keep it there (pic auth rekey passphrase goes back) \xc2\xb7 any other key: keep asking", a->cols);
        return;
    }
    {
        const char *prompt = a->lg == LG_KEY ? "API key for %s:"
                             : a->lg == LG_PASS_NEW ? "New passphrase for pic's credential store:"
                             : a->lg == LG_PASS_AGAIN ? "Same passphrase again:"
                                                      : "Passphrase for pic's credential store:";
        char head[160], dots[3 * 48 + 1] = "";
        size_t shown = 0;
        if (a->lg == LG_KEY && a->lg_label[0] && strcmp(a->lg_label, "default") != 0) {
            (void)snprintf(head, sizeof head, "API key \"%s\" for %s:", a->lg_label, a->lg_provider);
        } else {
            (void)snprintf(head, sizeof head, prompt, a->lg_provider);
        }
        for (size_t i = 0; i < a->lg_len; i++) {
            if (((unsigned char)a->lg_field[i] & 0xC0) != 0x80 && shown < 48) {
                memcpy(dots + 3 * shown++, "\xe2\x80\xa2", 3);
            }
        }
        dots[3 * shown] = '\0';
        add_fit(tail, BOLD, a->lg == LG_KEY ? "Log in with an API key" : "pic's credential store", a->cols);
        if (a->lg_request && a->lg_after == AFTER_RC) {
            add_fit(tail, DIM, "Remote control's keys are sealed in pic's credential store; /rc goes on once it opens.", a->cols);
        } else if (a->lg_request && a->lg_after == AFTER_ENDPOINT) {
            add_fit(tail, DIM, "The endpoint's key is sealed in pic's credential store; it is saved once the store opens.", a->cols);
        } else if (a->lg_request) {
            (void)snprintf(line, sizeof line, "The key for %s is in pic's credential store; your message is sent once it opens.",
                           a->lg_provider);
            add_fit(tail, DIM, line, a->cols);
        }
        (void)snprintf(line, sizeof line, "%s %s%s", head, dots, a->lg_len > 48 ? "\xe2\x80\xa6" : "");
        add_fit(tail, "", line, a->cols);
        if (a->lg_err[0]) {
            add_fit(tail, RED, a->lg_err, a->cols);
        }
        add_fit(tail, DIM,
                a->lg == LG_KEY ? "enter: save \xc2\xb7 esc: cancel \xc2\xb7 paste works; the key is sealed in ~/.pic/pic.sqlite"
                                : "enter: unlock \xc2\xb7 esc: cancel; the passphrase seals every stored key",
                a->cols);
    }
}

/* /login [PROVIDER]: the provider picker, or PROVIDER's method. */
static void login(app *a, const char *arg) {
    pic_model m;
    char name[128], err[256];
    if (!*arg) {
        login_picker(a);
        return;
    }
    (void)snprintf(name, sizeof name, "%s/x", arg);
    if (!pic_model_keyname(arg, &m) && (pic_model_resolve(name, &m, err, sizeof err) != 0 || strcmp(m.provider, arg) != 0)) {
        notice(a, RED, "unknown provider %s: the providers it could be are listed", arg);
        login_picker(a); /* a slip: as /model does for a model name */
        (void)snprintf(a->ov_filter, sizeof a->ov_filter, "%s", arg);
        ov_refilter(a);
        if (a->ov_m == 0) { /* nothing like it: all of them */
            a->ov_filter[0] = '\0';
            ov_refilter(a);
        }
        return;
    }
    if (login_provider(a, arg, &m) != 0) {
        return;
    }
    if (pic_cred_oauth_label(arg)) {
        login_open(a, arg, "Signing in stores the subscription's tokens, sealed, in ~/.pic/pic.sqlite.");
    } else {
        login_begin(a, arg, 0);
    }
}

static int add_key_name(void *ctx, const char *name, const char *kind, long long created_ms, long long used_ms) {
    app_text *t = ctx;
    (void)kind;
    (void)created_ms;
    (void)used_ms;
    if (t->len) {
        (void)text_add(t, ", ", 2);
    }
    (void)text_add(t, name, strlen(name));
    return 0;
}

/* /logout [PROVIDER]: without one, the stored names (Pi lists them). */
static void logout(app *a, const char *arg) {
    pic_cred_source was;
    if (!*arg) {
        app_text t = {NULL, 0, 0};
        (void)pic_cred_each(add_key_name, &t);
        if (t.len) {
            notice(a, DIM, "Stored keys: %s. /logout PROVIDER removes one.", t.buf);
        } else {
            notice(a, DIM, "No stored credentials to remove. /logout only removes credentials saved by /login; environment "
                           "variables and models.json config are unchanged.");
        }
        free(t.buf);
        return;
    }
    was = pic_cred_source_of(arg, NULL, NULL);
    switch (pic_cred_logout(arg)) {
    case 1:
        notice(a, DIM, "Removed the %s for %s. Environment variables and models.json config are unchanged.",
               was == PIC_CRED_STORED_OAUTH ? "sign-in" : "stored API key", arg);
        break;
    case 0:
        notice(a, DIM, "No stored credentials for %s. Environment variables and models.json config are unchanged.", arg);
        break;
    default:
        notice(a, RED, "could not write ~/.pic/pic.sqlite");
    }
}


/* A path the user typed, as a full path: relative ones belong to the
 * workspace (Pi's are relative to its working directory, the project), "~/"
 * is the home directory. */
static void in_workspace(const app *a, const char *p, char *out, size_t cap) {
    char real[PATH_MAX];
    const char *home = getenv("HOME");
    if (p[0] == '/') {
        (void)snprintf(out, cap, "%s", p);
    } else if (p[0] == '~' && p[1] == '/' && home) {
        (void)snprintf(out, cap, "%s/%s", home, p + 2);
    } else {
        (void)snprintf(out, cap, "%s/%s", realpath(a->o->workspace, real) ? real : a->o->workspace, p);
    }
}

/* /help TOPIC: the manual's topic as markdown between two rules, as
 * /changelog shows its text; keys adds the bindings in effect. */
/* The text just committed took N rows: in fullscreen, when it is longer than the transcript, the view
 * starts at its first line rather than its last, which is where reading begins. */
static void show_from_top(app *a, size_t n) {
    long keep = a->rows - 8; /* the transcript's rows, with room to spare for the dock */
    if (tui_render_is_fullscreen(a->r) && keep > 1 && (long)n > keep) {
        a->top_rows = (long)n - keep; /* the layout is only known after the next draw */
    }
}

static size_t wrapped_rows(const app *a, const char *text) {
    tui_lines w = {NULL, 0, 0};
    size_t n = 0;
    if (tui_wrap(text, strlen(text), transcript_cols(a), &w) == 0) {
        n = w.n;
    }
    tui_lines_clear(&w);
    return n;
}

static void help_topic(app *a, const char *name) {
    char *md = cl_help_text(name);
    tui_lines l = {NULL, 0, 0};
    tui_md_opts o;
    size_t cols = transcript_cols(a), shown;
    if (!md) {
        char *topics = cl_help_topics(", ");
        notice(a, RED, "no help topic %s; the topics: %s", name, topics ? topics : "");
        free(topics);
        return;
    }
    (void)tui_lines_add(&l, "", 0);
    (void)tui_border_line(NULL, NULL, cols, &l);
    md_opts(a, &o);
    (void)tui_markdown(md, strlen(md), cols, &o, &l);
    (void)tui_border_line(NULL, NULL, cols, &l);
    shown = l.n;
    commit_lines(a, &l);
    free(md);
    if (strcmp(name, "keys") == 0) {
        char *keys = a->km ? tui_keymap_hotkeys(a->km) : NULL;
        app_text t = {NULL, 0, 0};
        (void)text_add(&t, "In effect now:\n", 15);
        (void)text_add(&t, keys ? keys : "", keys ? strlen(keys) : 0);
        (void)text_add(&t, hotkeys_extra, strlen(hotkeys_extra));
        notice(a, DIM, "%s", t.buf ? t.buf : "");
        shown += t.buf ? wrapped_rows(a, t.buf) : 0;
        free(t.buf);
        free(keys);
    }
    show_from_top(a, shown);
}

/* The command nearest to the unknown LINE ("/name"), when it is a slip of a letter or two or another
 * program's name for one of ours; NULL when nothing is close. */
static const char *command_nearest(const app *a, const char *line) {
    static const char *const alias[][2] = {{"clear", "new"}, {"checkpoint", "rewind"}};
    const char *word = line + 1, *best = NULL;
    size_t len = strlen(word);
    int best_d = 3;
    for (size_t i = 0; i < sizeof alias / sizeof alias[0]; i++) {
        if (strcmp(word, alias[i][0]) == 0) {
            return alias[i][1];
        }
    }
    for (size_t i = 0; i < NCOMMANDS + a->tpl.n + 1; i++) {
        const char *name = i < NCOMMANDS ? commands[i].name : i - NCOMMANDS < a->tpl.n ? a->tpl.v[i - NCOMMANDS].name : "rc";
        int d = tui_edit_distance(word, name);
        if (d < best_d) {
            best_d = d;
            best = name;
        }
    }
    return best && best_d <= (len >= 5 ? 2 : 1) ? best : NULL;
}

/* An unknown command: the nearest one is put back in the editor, so Enter runs it. */
static void command_unknown(app *a, const char *line, const char *arg) {
    const char *near = command_nearest(a, line);
    if (near) {
        char fix[512];
        (void)snprintf(fix, sizeof fix, "/%s%s%s", near, *arg ? " " : "", arg);
        notice(a, RED, "unknown command %s: did you mean /%s? Enter runs it", line, near);
        tui_editor_set(a->ed, fix);
    } else {
        notice(a, RED, "unknown command %s (/help lists them)", line);
    }
}

static void app_command(app *a, char *line) {
    char *arg = line + strcspn(line, " \t");
    char *out = NULL;
    if (*arg) {
        *arg++ = '\0';
        arg += strspn(arg, " \t");
    }
    if (strcmp(line, "/quit") == 0 || strcmp(line, "/exit") == 0) {
        a->quit = 1;
    } else if (strcmp(line, "/restart") == 0) {
        up_restart_ask(a);
    } else if (strcmp(line, "/mouse") == 0) {
        if (*arg && strcmp(arg, "on") != 0 && strcmp(arg, "off") != 0) {
            notice(a, RED, "Usage: /mouse [on|off]");
        } else {
            mouse_set(a, *arg ? strcmp(arg, "on") == 0 : -1);
        }
    } else if (strcmp(line, "/help") == 0 && *arg) {
        help_topic(a, arg);
    } else if (strcmp(line, "/help") == 0) {
        notice(a, DIM,
               "Keys and commands\n"
               "  Stop      Esc, or Ctrl+C: stops the reply and keeps what it wrote\n"
               "  Undo      /rewind, or Esc Esc on an empty prompt: back to an earlier message\n"
               "  New       /new starts a conversation\n"
               "  Resume    /resume finds an earlier one; /tree switches branches\n"
               "  Model     /model picks one; /thinking sets how hard it thinks\n"
               "  Copy      /copy copies the last reply\n"
               "  Newline   \\ then Enter\n"
               "  Settings  /settings; /auth for keys and sign-ins\n"
               "  Quit      /quit, or Ctrl+D twice\n"
               "  More      /help keys: every key  /help slash: every command  /help TOPIC: the manual");
    } else if (strcmp(line, "/hotkeys") == 0) {
        char *keys = a->km ? tui_keymap_hotkeys(a->km) : NULL;
        app_text t = {NULL, 0, 0};
        (void)text_add(&t, keys ? keys : "", keys ? strlen(keys) : 0);
        (void)text_add(&t, hotkeys_extra, strlen(hotkeys_extra));
        notice(a, DIM, "%s", t.buf ? t.buf : "");
        show_from_top(a, t.buf ? wrapped_rows(a, t.buf) : 0);
        free(t.buf);
        free(keys);
    } else if (strcmp(line, "/new") == 0) {
        int had = a->conversation[0] != '\0';
        if (a->conversation[0] && !a->working) {
            hook_end(a, "clear");
        }
        a->conversation[0] = a->name[0] = a->pending_name[0] = a->conv_title[0] = a->unfinished[0] = '\0';
        a->ag.hud_n = a->ag.running = a->ag.perm = 0;
        a->in = a->out = a->context = 0;
        a->cost = 0;
        notice(a, DIM, had ? "\xe2\x94\x80 new conversation (the last one is in /resume) \xe2\x94\x80" : "\xe2\x94\x80 new conversation \xe2\x94\x80");
    } else if (strcmp(line, "/resume") == 0) {
        if (*arg) {
            resume_word(a, arg);
        } else {
            open_picker(a);
        }
    } else if (strcmp(line, "/delete") == 0) {
        if (*arg || a->conversation[0]) {
            trash_delete(a, *arg ? arg : a->conversation);
        } else {
            notice(a, RED, "/delete needs a conversation: give its ID or name, or press d on one in /resume");
        }
    } else if (strcmp(line, "/restore") == 0) {
        trash_restore(a, arg);
    } else if (strcmp(line, "/trash") == 0) {
        open_list(a, LIST_TRASH);
    } else if (strcmp(line, "/archived") == 0) {
        open_list(a, LIST_ARCHIVED);
    } else if (strcmp(line, "/model") == 0) {
        model_command(a, arg);
    } else if (strcmp(line, "/copy") == 0) {
        copy_last(a);
    } else if (strcmp(line, "/settings") == 0 || strcmp(line, "/config") == 0) {
        stg_open(a, NULL);
    } else if (strcmp(line, "/scoped-models") == 0) {
        scoped_open(a);
    } else if (strcmp(line, "/thinking") == 0) {
        ensure_level(a);
        if (!*arg) {
            thinking_open(a);
        } else if (a->nlvl <= 1) {
            notice(a, DIM, "%s does not support thinking levels", a->model);
        } else {
            int ok = 0;
            for (int i = 0; i < a->nlvl; i++) {
                ok |= strcmp(a->lvls[i], arg) == 0;
            }
            if (ok) {
                set_level(a, arg);
            } else {
                app_text t = {NULL, 0, 0};
                for (int i = 0; i < a->nlvl; i++) {
                    (void)text_add(&t, i ? ", " : "", i ? 2 : 0);
                    (void)text_add(&t, a->lvls[i], strlen(a->lvls[i]));
                }
                notice(a, RED, "%s does not take thinking level %s (it takes: %s)", a->model, arg, t.buf ? t.buf : "");
                free(t.buf);
            }
        }
    } else if (strcmp(line, "/reload") == 0) {
        char *ins = cl_field("get_context_files", NULL, NULL, "$.files[0]"), *def = cl_setting("defaultModel"),
             *hide = cl_setting("hideThinking");
        if (def && *def) {
            (void)snprintf(a->default_model, sizeof a->default_model, "%s", def);
        }
        a->hide_thinking = hide && strcmp(hide, "true") == 0;
        a->lvl_for[0] = '\0';
        load_models(a);
        load_templates(a);
        keys_load(a);
        themes_load(a);
        notice(a, DIM, "reloaded: %s; %zu prompt templates; %zu skills; %d models with a key; keybindings; %zu themes%s",
               ins && *ins ? "project instructions found (every request reads them afresh)" : "no project instructions (AGENTS.md, CLAUDE.md)",
               a->tpl.n, a->skl.n, a->nmodels, a->themes.n, refresh_catalog(a) ? " (the catalog is refreshing in the background)" : "");
        warn_flush(a);
        free(ins);
        free(def);
        free(hide);
    } else if (strcmp(line, "/trust") == 0) {
        if (*arg && strcmp(arg, "yes") != 0 && strcmp(arg, "no") != 0) {
            notice(a, RED, "/trust takes yes or no, or nothing to choose");
        } else if (*arg) {
            trust_save(a, strcmp(arg, "yes") == 0);
        } else {
            trust_open(a);
        }
    } else if (strcmp(line, "/import") == 0) {
        if (!*arg) {
            notice(a, RED, "/import needs the path of a Pi session file (.jsonl)");
        } else if (strcmp(arg, "-") == 0) {
            notice(a, RED, "the terminal interface reads the keyboard on stdin; run: pic import - < FILE");
        } else {
            const char *args[] = {"import", arg, NULL};
            if (run_sync(a, args, &out) == 0 && out) {
                out[strcspn(out, "\n")] = '\0';
                notice(a, DIM, "\xe2\x94\x80 imported %s as conversation %s \xe2\x94\x80", arg, out);
                resume(a, out);
            }
        }
    } else if (strcmp(line, "/changelog") == 0) {
        /* Pi's What's New: the entries oldest first, so the newest is next to
         * the editor, as markdown between two rules */
        app_text all = {NULL, 0, 0};
        app_text md = {NULL, 0, 0};
        tui_lines l = {NULL, 0, 0};
        tui_md_opts o;
        size_t cols = transcript_cols(a);
        const char *top;
        {
            char *text = cl_field("get_changelog", NULL, NULL, "$.text");
            if (text) {
                (void)text_add(&all, text, strlen(text));
            }
            free(text);
        }
        top = all.buf ? strstr(all.buf, "## ") : NULL;
        for (const char *end = top ? all.buf + all.len : NULL; top && end > top;) {
            const char *start = end - 1;
            while (start > top && !(start[-1] == '\n' && strncmp(start, "## ", 3) == 0)) {
                start--;
            }
            if (md.len) {
                (void)text_add(&md, "\n\n", 2);
            }
            (void)text_add(&md, start, (size_t)(end - start));
            end = start;
        }
        (void)tui_lines_add(&l, "", 0);
        (void)tui_border_line(NULL, NULL, cols, &l);
        commit_lines(a, &l);
        notice(a, BOLD, "What's New");
        (void)tui_lines_add(&l, "", 0);
        md_opts(a, &o);
        (void)tui_markdown(md.buf ? md.buf : "No changelog entries found.", md.buf ? md.len : 27, cols, &o, &l);
        (void)tui_border_line(NULL, NULL, cols, &l);
        commit_lines(a, &l);
        free(md.buf);
        free(all.buf);
    } else if (strcmp(line, "/bug") == 0) {
        char real[PATH_MAX];
        long long id = *arg ? cl_bug_add(trust_path(a, real), a->conversation, a->model, arg) : -1;
        if (!*arg) {
            notice(a, RED, "/bug needs a description");
        } else if (id < 0) {
            notice(a, RED, "could not record the bug report");
        } else {
            notice(a, DIM, "bug %lld recorded in ~/.pic/pic.sqlite (table picu_bug); nothing was sent", id);
        }
    } else if (strcmp(line, "/remote-control") == 0 || strcmp(line, "/rc") == 0) {
        remote_open(a, arg);
    } else if (strcmp(line, "/logout") == 0 && !*arg) {
        au_open(a, "d removes the selected key or sign-in");
    } else if (strcmp(line, "/login") == 0) {
        login(a, arg);
    } else if (strcmp(line, "/logout") == 0) {
        logout(a, arg);
    } else if (strcmp(line, "/auth") == 0 || strcmp(line, "/key") == 0) {
        au_open(a, NULL);
    } else if (strcmp(line, "/mcp") == 0) {
        mc_command(a, arg);
    } else if (strcmp(line, "/agents") == 0) {
        ag_command(a, arg);
    } else if (strcmp(line, "/portal") == 0) {
        portal_command(a, arg);
    } else if (strcmp(line, "/back") == 0) {
        if (a->pt.on) {
            portal_close(a);
        } else {
            notice(a, DIM, "not in Portal Mode (use /portal SLUG or /agents)");
        }
    } else if (strcmp(line, "/to") == 0) {
        ag_to_command(a, arg);
    } else if (strcmp(line, "/codemode") == 0) {
        codemode_switch(a, arg);
    } else if (strcmp(line, "/permissions") == 0) {
        permissions_command(a, arg);
    } else if (strcmp(line, "/loop") == 0) {
        wk_command(a, arg);
    } else if (strcmp(line, "/stop") == 0) {
        wk_stop_all(a);
    } else if (strcmp(line, "/monitor") == 0) {
        wk_monitor(a, arg);
    } else if (strcmp(line, "/goal") == 0) {
        wk_goal(a, arg);
    } else if (!a->conversation[0]) {
        if (strcmp(line, "/compact") == 0) {
            compact_start(a, arg); /* Pi's "Nothing to compact (session too small)" */
        } else if (strcmp(line, "/name") == 0 || strcmp(line, "/fork") == 0 ||
            strcmp(line, "/session") == 0 || strcmp(line, "/clone") == 0 || strcmp(line, "/export") == 0 ||
            strcmp(line, "/tree") == 0 || strcmp(line, "/share") == 0 || strcmp(line, "/rewind") == 0) {
            notice(a, RED, "%s needs a conversation: send a message first", line);
        } else {
            command_unknown(a, line, arg);
        }
    } else if (strcmp(line, "/name") == 0 && *arg) {
        const char *args[] = {"name", a->conversation, arg, NULL};
        if (run_sync(a, args, &out) == 0) {
            (void)snprintf(a->name, sizeof a->name, "%s", arg);
            notice(a, DIM, "named %s", arg);
        }
    } else if (strcmp(line, "/fork") == 0 && !*arg) {
        fork_open(a);
    } else if (strcmp(line, "/rewind") == 0) {
        rewind_open(a);
    } else if (strcmp(line, "/fork") == 0 || strcmp(line, "/clone") == 0) {
        int at = strcmp(line, "/fork") == 0 && *arg;
        const char *args[] = {"fork", a->conversation, at ? "--at" : NULL, at ? arg : NULL, NULL};
        if (run_sync(a, args, &out) == 0 && out) {
            out[strcspn(out, "\n")] = '\0';
            notice(a, DIM, "\xe2\x94\x80 %s: now in %s \xe2\x94\x80", strcmp(line, "/clone") == 0 ? "cloned" : "forked", out);
            if (!a->working) {
                hook_end(a, "other");
            }
            (void)snprintf(a->conversation, sizeof a->conversation, "%s", out);
            a->name[0] = a->conv_title[0] = '\0';
        }
    } else if (strcmp(line, "/compact") == 0) {
        compact_start(a, arg);
    } else if (strcmp(line, "/export") == 0) {
        size_t n = strlen(arg);
        if (strcmp(arg, "-") == 0) {
            notice(a, RED, "the page would land in this terminal; run: pic export --html %s -", a->conversation);
        } else if (!*arg || (n > 5 && strcmp(arg + n - 5, ".html") == 0)) {
            char dflt[96], path[PATH_MAX + 128];
            (void)snprintf(dflt, sizeof dflt, "pic-session-%s.html", a->conversation);
            in_workspace(a, *arg ? arg : dflt, path, sizeof path);
            const char *args[] = {"export", "--html", a->conversation, path, NULL};
            if (run_sync(a, args, &out) == 0) {
                notice(a, DIM, "written to %s as one self-contained web page", path);
            }
        } else {
            char path[PATH_MAX + 128];
            in_workspace(a, arg, path, sizeof path);
            const char *args[] = {"export", "--pi", path, NULL};
            if (run_sync(a, args, &out) == 0) {
                notice(a, DIM, "written to %s as Pi session files (one per conversation)", path);
            }
        }
    } else if (strcmp(line, "/tree") == 0) {
        tree_open(a, NULL, 0);
    } else if (strcmp(line, "/share") == 0) {
        share_confirm(a);
    } else if (strcmp(line, "/session") == 0) {
        char a1[16], a2[16], a3[16], a4[16], a5[16];
        fmt_tokens(a->in, a1, sizeof a1);
        fmt_tokens(a->out, a2, sizeof a2);
        fmt_tokens(a->cache_read, a3, sizeof a3);
        fmt_tokens(a->cache_write, a4, sizeof a4);
        fmt_tokens(a->context, a5, sizeof a5);
        notice(a, DIM,
               "conversation %s%s%s%s\nmodel        %s\ntokens       in %s, out %s, cache read %s, cache write %s "
               "(this window)\ncontext      %s of %ld\njournal      %s\nPi rows      ~/.pic/pic.sqlite (written after each "
               "request, for ctx)",
               a->conversation, a->name[0] ? " (" : "", a->name, a->name[0] ? ")" : "", a->model, a1, a2, a3, a4, a5,
               a->window, a->o->db);
    } else if (strcmp(line, "/name") == 0) {
        notice(a, RED, "/name needs a NAME");
    } else {
        command_unknown(a, line, arg);
    }
    free(out);
}

/* Enter, or (follow) Alt+Enter. While a reply runs the message goes to it as
 * Pi's steer (Enter) or follow_up; /commands wait for it to end (they need the
 * journal it holds), as does everything when it takes no commands. */
static void submit_mode(app *a, char *msg, int follow, const tui_attachment *images, size_t nimages) {
    if (a->branch_custom) { /* the custom prompt for a branch summary */
        a->branch_custom = 0;
        tree_go(a, 1, msg);
        return;
    }
    if (strcmp(msg, "/settings") == 0 || strcmp(msg, "/config") == 0) { /* at once, even while a reply runs */
        stg_open(a, NULL);
        return;
    }
    if (strcmp(msg, "/model") == 0 || strncmp(msg, "/model ", 7) == 0 || strcmp(msg, "/permissions") == 0 ||
        strncmp(msg, "/permissions ", 13) == 0) { /* at once too: set_permission_mode and model take effect immediately */
        char *line = strdup(msg);
        if (line) {
            app_command(a, line);
        }
        free(line);
        return;
    }
    if (strcmp(msg, "/restart") == 0) { /* at once: while a reply runs it says it waits for it */
        up_restart_ask(a);
        return;
    }
    if (run_bang(a, msg)) {
        return;
    }
    if (msg[0] == '/' && !a->working && !template_for(a, msg) && !skill_for(a, msg) &&
        (a->skill_commands || strncmp(msg, "/skill:", 7) != 0)) {
        app_command(a, msg);
    } else if (a->working) {
        int plain = msg[0] != '/' || template_for(a, msg) || skill_for(a, msg) ||
                    (!a->skill_commands && strncmp(msg, "/skill:", 7) == 0);
        if (plain && !a->interrupted && !a->finishing && a->nsent + a->nsteer + a->nfollow < MAX_QUEUED &&
            send_message(a, follow ? "follow_up" : "steer", msg, images, nimages) == 0) {
            a->sent_q[a->nsent++] = strdup(msg);
        } else if (a->nqueue < MAX_QUEUED) {
            a->queue[a->nqueue++] = strdup(msg);
        }
    } else if (a->bash.running) { /* Pi lets them overlap; here the command holds the journal: after it */
        if (a->nqueue < MAX_QUEUED) {
            a->queue[a->nqueue++] = strdup(msg);
        }
    } else {
        start_request(a, msg, images, nimages);
    }
}

static void submit(app *a, char *msg) { submit_mode(a, msg, 0, NULL, 0); }

/* The texts come back to the editor in front of what is typed there,
 * blank-line separated, as Pi's restoreQueuedMessagesToEditor does. */
static void restore_texts(app *a, char *const *texts, int n) {
    app_text t = {NULL, 0, 0};
    char *cur;
    for (int i = 0; i < n; i++) {
        (void)text_add(&t, texts[i], strlen(texts[i]));
        if (i + 1 < n) {
            (void)text_add(&t, "\n\n", 2);
        }
    }
    cur = tui_editor_expanded(a->ed);
    if (cur && cur[strspn(cur, " \t\n")]) {
        (void)text_add(&t, "\n\n", 2);
        (void)text_add(&t, cur, strlen(cur));
    }
    free(cur);
    tui_editor_set(a->ed, t.buf ? t.buf : "");
    free(t.buf);
}

/* The messages the app itself holds (/commands, and what the child could not take)
 * back to the editor. Returns how many. */
static int restore_queue(app *a) {
    int n = a->nqueue;
    if (n == 0) {
        return 0;
    }
    restore_texts(a, a->queue, n);
    for (int i = 0; i < n; i++) {
        free(a->queue[i]);
    }
    a->nqueue = 0;
    return n;
}

/* Alt+Up, and Esc on a running reply: the queue comes back to the editor. The
 * child owns steering and follow-ups, so it is asked (clear_queue) and the
 * answer carries them; the rest is local. notify: say how many came back. */
static void dequeue(app *a, int notify) {
    if (a->working && a->run.in >= 0 && (a->nsteer + a->nfollow + a->nsent) > 0 && !a->clear_sent &&
        send_command(a, "{\"id\":\"dequeue\",\"type\":\"clear_queue\"}") == 0) {
        a->clear_sent = 1;
        a->clear_notice = notify;
        return;
    }
    {
        int n = restore_queue(a);
        if (notify) {
            if (n) {
                notice(a, DIM, "Restored %d queued message%s to editor", n, n > 1 ? "s" : "");
            } else {
                notice(a, DIM, "No queued messages to restore");
            }
        }
    }
}

/* A fresh renderer over the live area: after the terminal was handed to
 * another program and given back. */
static void reset_screen(app *a) {
    (void)tui_term_raw(STDIN_FILENO);
    tui_term_size(STDOUT_FILENO, &a->cols, &a->rows);
    tui_render_size(a->r, a->cols, a->rows);
    (void)tui_render_resume(a->r);
    a->title[0] = '\0';
    sync_progress(a);
    term_status_restore(a);
}

/* Ctrl+Z: put the terminal back, stop, and come back on SIGCONT. */
static void suspend_ui(app *a) {
    (void)tui_render_pause(a->r);
    tui_term_restore();
    (void)signal(SIGTSTP, SIG_DFL);
    (void)raise(SIGTSTP);
    reset_screen(a);
}

/* Splits CMD in-place into argv[0..cap-1] honoring spaces/tabs and single/double quotes. */
static int split_cmd_words(char *s, char **argv, int cap) {
    int n = 0;
    while (s && *s && n < cap) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
            s++;
        }
        if (!*s) {
            break;
        }
        argv[n++] = s;
        char *dst = s, quote = 0;
        while (*s) {
            if (quote) {
                if (*s == quote) {
                    quote = 0;
                    s++;
                } else if (quote == '"' && *s == '\\' && (s[1] == '"' || s[1] == '\\')) {
                    *dst++ = s[1];
                    s += 2;
                } else {
                    *dst++ = *s++;
                }
            } else if (*s == '\'' || *s == '"') {
                quote = *s++;
            } else if (*s == '\\' && s[1]) {
                *dst++ = s[1];
                s += 2;
            } else if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
                s++;
                break;
            } else {
                *dst++ = *s++;
            }
        }
        *dst = '\0';
    }
    return n;
}

/* Ctrl+G: the editor's text in a temporary file for $VISUAL / $EDITOR; what
 * it holds afterwards replaces the text (Pi's external-editor.ts). */
static void external_editor(app *a) {
    char *ext = cl_effective("externalEditor");
    const char *cmd = ext && ext[strspn(ext, " \t")] ? ext : getenv("VISUAL");
    char dir[PATH_MAX], file[PATH_MAX + 16], *content, *argv[16], *copy;
    const char *tmp = getenv("TMPDIR");
    int n = 0, status = 0;
    pid_t pid;
    FILE *f;
    if (!cmd || !*cmd) {
        cmd = getenv("EDITOR");
    }
    if (!cmd || !*cmd) {
        free(ext);
        notice(a, YELLOW, "No editor configured. Set $VISUAL or $EDITOR environment variable.");
        return;
    }
    (void)snprintf(dir, sizeof dir, "%s/pic-editor-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(dir)) {
        free(ext);
        notice(a, RED, "could not create a temporary file: %s", strerror(errno));
        return;
    }
    (void)snprintf(file, sizeof file, "%s/prompt.md", dir);
    content = tui_editor_expanded(a->ed);
    f = fopen(file, "w");
    if (!f || !content || fputs(content, f) == EOF) {
        notice(a, RED, "could not write %s", file);
        if (f) {
            (void)fclose(f);
        }
        free(content);
        free(ext);
        (void)unlink(file);
        (void)rmdir(dir);
        return;
    }
    (void)fclose(f);
    free(content);
    copy = strdup(cmd);
    n = copy ? split_cmd_words(copy, argv, 14) : 0;
    argv[n++] = file;
    argv[n] = NULL;
    (void)tui_render_pause(a->r);
    tui_term_restore();
    printf("Launching external editor: %s\npic will resume when the editor exits.\n", cmd);
    (void)fflush(stdout);
    pid = n > 1 ? fork() : -1;
    if (pid == 0) {
        (void)signal(SIGINT, SIG_DFL);
        execvp(argv[0], argv);
        _exit(127);
    }
    while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    reset_screen(a);
    if (pid < 0 || (WIFEXITED(status) && WEXITSTATUS(status) == 127)) {
        notice(a, YELLOW, "Failed to launch external editor: %s", cmd);
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        notice(a, YELLOW, "External editor exited with %s %d; prompt unchanged", WIFEXITED(status) ? "code" : "signal",
               WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
    } else {
        char *got = NULL;
        size_t len = 0;
        f = fopen(file, "r");
        if (f) {
            char buf[4096];
            size_t k;
            app_text t = {NULL, 0, 0};
            while ((k = fread(buf, 1, sizeof buf, f)) > 0) {
                (void)text_add(&t, buf, k);
            }
            (void)fclose(f);
            got = t.buf ? t.buf : strdup("");
            len = t.len;
        }
        if (got) {
            const char *body = len >= 3 && memcmp(got, "\xEF\xBB\xBF", 3) == 0 ? got + 3 : got;
            size_t bl = strlen(body);
            char *clean;
            if (bl > 0 && body[bl - 1] == '\n') {
                bl--;
            }
            clean = strndup(body, bl);
            if (clean) {
                tui_editor_set(a->ed, clean);
            }
            free(clean);
            free(got);
        }
    }
    free(copy);
    free(ext);
    (void)unlink(file);
    (void)rmdir(dir);
}

/* Writes the terminal title when it changed: "pic - NAME - DIR". */
static void sync_title(app *a) {
    char t[320];
    tui_title(a->o->workspace, a->name, t, sizeof t);
    if (strcmp(t, a->title) != 0) {
        ssize_t w = write(STDOUT_FILENO, t, strlen(t));
        (void)w;
        (void)snprintf(a->title, sizeof a->title, "%s", t);
    }
}

/* ---- keys -------------------------------------------------------------- */

static int over_ssh(void) {
    return getenv("SSH_CONNECTION") || getenv("SSH_CLIENT") || getenv("SSH_TTY");
}

static void mouse_sync(app *a) {
    tui_term_mouse(a->mouse_on && !a->mouse_released);
}

/* A key or the window's focus coming back ends a right click's release. */
static void mouse_take_back(app *a) {
    if (a->mouse_released) {
        a->mouse_released = 0;
        a->released_why = NULL;
        mouse_sync(a);
    }
}

/* The mouse setting auto: on, except in Apple's Terminal, which never passes Cmd-C to the program and copies only
 * its own selection, so with the mouse taken Cmd-C beeps; left to it, its selection, Cmd-C and Cmd-double-click
 * work. Inside tmux TERM_PROGRAM is tmux's. */
static int mouse_auto(void) {
    const char *tp = getenv("TERM_PROGRAM");
    return !(tp && strcmp(tp, "Apple_Terminal") == 0);
}

/* The mouse setting, at start and when /settings changes it. 1 when auto left the mouse to the terminal. */
static int mouse_apply(app *a) {
    char *v = cl_effective("mouse");
    int automatic = !v || strcmp(v, "auto") == 0;
    a->mouse_on = automatic ? mouse_auto() : strcmp(v, "off") != 0;
    a->mouse_released = 0;
    free(v);
    mouse_sync(a);
    return automatic && !a->mouse_on;
}

/* Alt+M and /mouse: capture on or off for this session (ON -1: the other way). */
static void mouse_set(app *a, int on) {
    if (on < 0) {
        on = !(a->mouse_on && !a->mouse_released);
    }
    a->mouse_on = on;
    a->mouse_released = 0;
    a->press_x = -1;
    mouse_sync(a);
    notice(a, DIM,
           on ? "Mouse on for this session: the wheel scrolls, a drag copies, a click opens a link; a right click hands "
                "it to the terminal. /settings saves it."
              : "Mouse off for this session: the terminal selects, scrolls its own way and opens links; PageUp and PageDown "
                "scroll the transcript. /settings saves it.");
}

/* A plain click on a hyperlink in the transcript: opened here, or over ssh (where this machine's opener is the
 * wrong one) a hint for the terminal's own way. */
static void link_click(app *a, int x, int y) {
    char *url = tui_render_link_at(a->r, x, y);
    long t = now_ms();
    if (!url) {
        return;
    }
    if (x == a->link_x && y == a->link_y && t - a->link_at < 500) { /* a double click (Terminal's Cmd-double-click) */
        free(url);
        return;
    }
    a->link_x = x, a->link_y = y, a->link_at = t;
    if (over_ssh() && strncmp(url, "file://", 7) == 0) {
        /* a path on this machine, which the user's terminal cannot open: the path, decoded and copied */
        char *o = url;
        for (const char *p = url + 7; *p; p++) {
            unsigned v;
            if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) && sscanf(p + 1, "%2x", &v) == 1 && v) {
                *o++ = (char)v;
                p += 2;
            } else {
                *o++ = *p;
            }
        }
        *o = '\0';
        copy_text(url);
        flash_for(a, "this file is on the remote machine; its path is copied", 4000);
    } else if (!tui_link_safe(url)) {
        flash_for(a, "pic does not open that kind of link", 3000);
    } else if (over_ssh()) {
        /* this machine's opener would open it on the wrong computer: the next click goes to the user's terminal,
         * and OSC 52 puts the address on their clipboard for a terminal (or mosh) that drops OSC 8 */
        copy_text(url);
        a->mouse_released = 1;
        a->released_why = MOUSE_RELEASED_LINK;
        a->press_x = -1;
        mouse_sync(a);
    } else if (pic_host_open(url) != 0) {
        flash_for(a, "no program here opens that link", 3000);
    }
    free(url);
}

/* A click on the footer's model, thinking level or key opens what /model, /thinking or /auth would,
 * at once, even while a reply streams. 1 when the click was on one of them. */
static int footer_click(app *a, int x, int y) {
    int part = -1;
    if (y != a->rows - 1 || !tui_render_is_fullscreen(a->r) || !a->mouse_on || a->mouse_released) {
        return 0;
    }
    for (int i = 0; i < 3; i++) {
        if (a->ft_hit[2 * i] >= 0 && x >= a->ft_hit[2 * i] && x < a->ft_hit[2 * i + 1]) {
            part = i;
        }
    }
    if (part < 0) {
        return 0;
    }
    if (a->ov || a->mp_open || a->sp.on || a->au.on || a->mc.on) { /* one panel at a time */
        return 1;
    }
    if (a->pt.on) {
        if (part == 0) {
            portal_open_models(a);
        } else if (part == 1) {
            portal_cycle_effort(a);
        }
        return 1;
    }
    if (part == 0) {
        open_models(a, NULL);
    } else if (part == 1) {
        thinking_open(a);
    } else {
        au_open(a, NULL);
    }
    return 1;
}

/* Fullscreen mouse input: the wheel scrolls the transcript (Alt: five times
 * as far, as Pi's), the left button selects in it or opens a link it clicks,
 * the right button hands the mouse to the terminal (its menu, its selection,
 * its own link clicks) until the next key. */
static void app_on_mouse(app *a, const tui_key *k) {
    if (k->mouse == TUI_MOUSE_PRESS && k->button == 0) {
        int sh = tui_render_search_hit(a->r, k->mx, k->my);
        if (sh != 0) {
            a->press_x = -1;
            if (sh == -1 || sh == 1) {
                tui_render_search_step(a->r, sh);
            }
            return;
        }
    }
    if (k->mouse == TUI_MOUSE_PRESS && k->button == 0 && tui_render_jump_hit(a->r, k->mx, k->my)) {
        (void)tui_render_edge(a->r, 1); /* a click on the jump-to-latest button */
    } else if (k->mouse == TUI_MOUSE_WHEEL) {
        int lines = tui_wheel_next(&a->wheel, k->button, (double)now_ms());
        (void)tui_render_scroll(a->r, (long)k->button * lines * (k->alt ? 5 : 1));
    } else if (k->button == 2 && k->mouse == TUI_MOUSE_PRESS) {
        a->mouse_released = 1;
        a->released_why = NULL;
        a->press_x = -1;
        mouse_sync(a);
    } else if (k->button == 0) {
        int sel = tui_render_mouse(a->r, k->mouse, k->mx, k->my);
        if (k->mouse == TUI_MOUSE_PRESS) {
            a->press_x = k->mx;
            a->press_y = k->my;
        } else if (k->mouse == TUI_MOUSE_RELEASE) {
            int click = !sel && a->press_x == k->mx && a->press_y == k->my;
            a->press_x = -1;
            if (click && a->rc_x >= 0 && k->mx >= a->rc_x && k->my == a->rows - 2 && tui_render_is_fullscreen(a->r)) {
                char cmd[] = "/rc"; /* the footer's "/rc" */
                submit(a, cmd);
            } else if (click && footer_click(a, k->mx, k->my)) {
                (void)0;
            } else if (click) {
                link_click(a, k->mx, k->my);
            }
        }
        if (sel && a->copy_on_select) {
            (void)copy_selection(a);
        }
    }
}

/* Pi's tui.altScreen keys: PageUp/PageDown and Ctrl+Home/Ctrl+End move the
 * transcript in fullscreen. 1 when the key was one of them. */
static int scroll_key(app *a, const tui_key *k) {
    if (!tui_render_is_fullscreen(a->r)) {
        return 0;
    }
    switch (k->kind) {
    case TUI_KEY_PAGEUP: (void)tui_render_page(a->r, -1); return 1;
    case TUI_KEY_PAGEDOWN: (void)tui_render_page(a->r, 1); return 1;
    case TUI_KEY_CTRL_HOME: (void)tui_render_edge(a->r, 0); return 1;
    case TUI_KEY_CTRL_END: (void)tui_render_edge(a->r, 1); return 1;
    case TUI_KEY_ACTION: { /* Pi's tui.altScreen half-page and line actions */
        long half = (a->rows > 4 ? a->rows - 4 : 1) / 2 > 0 ? (a->rows > 4 ? a->rows - 4 : 1) / 2 : 1;
        switch (k->action) {
        case TUI_ACT_SCROLL_HALF_UP: (void)tui_render_scroll(a->r, -half); return 1;
        case TUI_ACT_SCROLL_HALF_DOWN: (void)tui_render_scroll(a->r, half); return 1;
        case TUI_ACT_SCROLL_LINE_UP: (void)tui_render_scroll(a->r, -1); return 1;
        case TUI_ACT_SCROLL_LINE_DOWN: (void)tui_render_scroll(a->r, 1); return 1;
        default: return 0;
        }
    }
    default: return 0;
    }
}

/* Text at the editor's cursor as a bracketed paste would put it. */
static void paste_into_editor(app *a, char *t, size_t n) {
    tui_key k = {.kind = TUI_KEY_PASTE, .paste = t, .paste_len = n};
    (void)tui_editor_key(a->ed, &k);
}

/* Validates and attaches IMG_DATA (transfers ownership on success, frees on refusal). */
static void paste_notice_err(app *a, const char *why) {
    if (a->pt.on) {
        pt_notice(a, RED, "Failed to paste from clipboard: %s", why);
    } else {
        notice(a, RED, "Failed to paste from clipboard: %s", why);
    }
}

static int attach_image_bytes(app *a, unsigned char *img_data, size_t img_len) {
    char *blk = cl_effective("images.blockImages");
    char *ar = cl_effective("images.autoResize");
    int blocked = blk && strcmp(blk, "true") == 0;
    int auto_resize = !ar || strcmp(ar, "false") != 0;
    pic_image im = {.mime = NULL, .data = img_data, .len = img_len};
    char why[160] = "";
    free(blk);
    free(ar);
    if (blocked) {
        paste_notice_err(a, PIC_IMAGE_BLOCKED);
        free(img_data);
        return -1;
    }
    if (tui_editor_attached(a->ed) >= PIC_REQUEST_IMAGES) {
        char cap_msg[96];
        (void)snprintf(cap_msg, sizeof cap_msg, "at most %d images go with a message", PIC_REQUEST_IMAGES);
        paste_notice_err(a, cap_msg);
        free(img_data);
        return -1;
    }
    {
        int rc = pic_image_inspect(&im, NULL, why, sizeof why);
        if (rc == PIC_IMAGE_OK && !auto_resize) {
            rc = pic_image_fit(&im, why, sizeof why);
        }
        if (rc != PIC_IMAGE_OK && rc != PIC_IMAGE_UNSUPPORTED) {
            paste_notice_err(a, why[0] ? why : "not a supported image");
            free(img_data);
            return -1;
        }
    }
    if (tui_editor_attach(a->ed, img_data, img_len) > 0) {
        return 0;
    }
    free(img_data);
    return -1;
}

static int paste_hex(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

/* Normalizes one candidate file path (file:// URL, ~/ expansion, percent decoding). Returns 0 on success. */
static int normalize_paste_path(const char *raw, size_t raw_len, char *out, size_t cap) {
    const char *p = raw, *end = raw + raw_len;
    size_t n = 0;
    int is_file_url = 0;
    if (!raw || !out || cap < 2) {
        return -1;
    }
    if (raw_len >= 2 && p[0] == '@' && (p[1] == '/' || p[1] == '~')) {
        p++;
        raw_len--;
    }
    if (raw_len >= 7 && strncmp(p, "file://", 7) == 0) {
        is_file_url = 1;
        p += 7;
        if ((size_t)(end - p) >= 9 && strncmp(p, "localhost/", 10) == 0) {
            p += 9;
        }
    }
    if (!is_file_url && end - p >= 2 && p[0] == '~' && p[1] == '/') {
        const char *home = getenv("HOME");
        if (home && *home) {
            size_t hl = strlen(home);
            if (hl + 1 >= cap) {
                return -1;
            }
            memcpy(out, home, hl);
            n = hl;
            p++; /* keep '/' */
        }
    }
    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        if (c == '%' && is_file_url && p + 1 < end) {
            int hi = paste_hex(p[0]), lo = paste_hex(p[1]);
            if (hi >= 0 && lo >= 0) {
                c = (unsigned char)((hi << 4) | lo);
                p += 2;
            }
        }
        if (c == '\0' || c < 0x20 || c == 0x7f) {
            return -1;
        }
        if (n + 1 >= cap) {
            return -1;
        }
        out[n++] = (char)c;
    }
    out[n] = '\0';
    return n > 0 ? 0 : -1;
}

/* Recognizes HEIC/HEIF and TIFF magic bytes that macOS AppKit can convert to PNG. */
static int hdr_is_convertible_image(const unsigned char *h, size_t n) {
    if (n >= 4 && ((h[0] == 'I' && h[1] == 'I' && h[2] == 42 && h[3] == 0) ||
                   (h[0] == 'M' && h[1] == 'M' && h[2] == 0 && h[3] == 42))) {
        return 1;
    }
    if (n >= 12 && memcmp(h + 4, "ftyp", 4) == 0) {
        const char *brands[] = {"heic", "heix", "hevc", "hevx", "mif1", "msf1", "heis", "hevm"};
        for (size_t i = 0; i < sizeof brands / sizeof brands[0]; i++) {
            if (memcmp(h + 8, brands[i], 4) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

/* Checks whether PATH is an existing regular file whose magic bytes sniff as a supported image.
 * Returns 1 for natively supported formats, 2 for macOS-convertible formats (HEIC/TIFF), 0 otherwise. */
static int path_is_image_file(const char *path, size_t *size_out) {
    struct stat st;
    unsigned char hdr[64];
    int fd;
    ssize_t got;
    if (!path || !*path || stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (size_t)st.st_size > (32u << 20)) {
        return 0;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    got = read(fd, hdr, sizeof hdr);
    close(fd);
    if (got <= 0) {
        return 0;
    }
    if (size_out) {
        *size_out = (size_t)st.st_size;
    }
    if (pic_image_sniff(hdr, (size_t)got)) {
        return 1;
    }
#ifdef __APPLE__
    if (hdr_is_convertible_image(hdr, (size_t)got)) {
        return 2;
    }
#else
    (void)hdr_is_convertible_image;
#endif
    return 0;
}

static unsigned char *read_image_file_bytes(const char *path, size_t expect_len) {
    unsigned char *buf = malloc(expect_len + 1);
    size_t got = 0;
    int fd;
    if (!buf) {
        return NULL;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        free(buf);
        return NULL;
    }
    while (got < expect_len) {
        ssize_t r = read(fd, buf + got, expect_len - got);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    close(fd);
    if (got != expect_len) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    return buf;
}

/* If TEXT consists solely of one or more local image file paths (e.g. Finder copy, drag-and-drop,
 * or terminal Cmd+V temp image path), attaches them as [image #N] and returns 1; else 0. */
static int try_attach_image_paths(app *a, const char *text, size_t len, int newline_only) {
    char paths[PIC_REQUEST_IMAGES][PATH_MAX];
    size_t sizes[PIC_REQUEST_IMAGES];
    int kinds[PIC_REQUEST_IMAGES];
    size_t npaths = 0;
    const char *p = text, *end = text + len;
    if (!text || len == 0) {
        return 0;
    }
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        p++;
    }
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        end--;
    }
    if (p >= end) {
        return 0;
    }
    /* Fast path: the entire trimmed paste is one unquoted image path (including unescaped spaces). */
    if (!newline_only && !memchr(p, '\n', (size_t)(end - p))) {
        char single[PATH_MAX];
        int k;
        if (normalize_paste_path(p, (size_t)(end - p), single, sizeof single) == 0 &&
            (k = path_is_image_file(single, &sizes[0])) > 0) {
            (void)snprintf(paths[0], sizeof paths[0], "%s", single);
            kinds[0] = k;
            npaths = 1;
        }
    }
    if (npaths == 0 && newline_only) {
        const char *q = p;
        while (q < end) {
            const char *nl = memchr(q, '\n', (size_t)(end - q));
            const char *le = nl ? nl : end;
            while (le > q && le[-1] == '\r') {
                le--;
            }
            if (le > q) {
                int k;
                if (npaths >= PIC_REQUEST_IMAGES ||
                    normalize_paste_path(q, (size_t)(le - q), paths[npaths], sizeof paths[npaths]) != 0 ||
                    (k = path_is_image_file(paths[npaths], &sizes[npaths])) == 0) {
                    return 0;
                }
                kinds[npaths] = k;
                npaths++;
            }
            q = nl ? nl + 1 : end;
        }
    } else if (npaths == 0) {
        const char *q = p;
        while (q < end) {
            char tok[PATH_MAX];
            size_t tn = 0;
            int k;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) {
                q++;
            }
            if (q >= end) {
                break;
            }
            if (*q == '\'' || *q == '"') {
                char quote = *q++;
                while (q < end && *q != quote) {
                    if (quote == '"' && *q == '\\' && q + 1 < end) {
                        q++;
                    }
                    if (tn + 1 >= sizeof tok) {
                        return 0;
                    }
                    tok[tn++] = *q++;
                }
                if (q >= end || *q != quote) {
                    return 0;
                }
                q++;
            } else {
                while (q < end && *q != ' ' && *q != '\t' && *q != '\r' && *q != '\n') {
                    if (*q == '\\' && q + 1 < end) {
                        q++;
                    }
                    if (tn + 1 >= sizeof tok) {
                        return 0;
                    }
                    tok[tn++] = *q++;
                }
            }
            tok[tn] = '\0';
            if (tn == 0 || npaths >= PIC_REQUEST_IMAGES ||
                normalize_paste_path(tok, tn, paths[npaths], sizeof paths[npaths]) != 0 ||
                (k = path_is_image_file(paths[npaths], &sizes[npaths])) == 0) {
                return 0;
            }
            kinds[npaths] = k;
            npaths++;
        }
    }
    if (npaths == 0) {
        return 0;
    }
    for (size_t i = 0; i < npaths; i++) {
        unsigned char *bytes = NULL;
        size_t blen = 0;
        if (kinds[i] == 2) {
            if (tui_clipboard_file_to_png(paths[i], &bytes, &blen) != 0) {
                paste_notice_err(a, "could not convert image file to PNG");
                return 1;
            }
        } else {
            bytes = read_image_file_bytes(paths[i], sizes[i]);
            blen = sizes[i];
            if (!bytes) {
                paste_notice_err(a, "could not read image file");
                return 1;
            }
        }
        if (attach_image_bytes(a, bytes, blen) != 0) {
            return 1;
        }
    }
    return 1;
}

/* Ctrl+V, Pi's handleClipboardPaste: image files and clipboard images attach
 * as "[image #N]"; other copied files go in as their paths (with a space where
 * they would touch a word), else the clipboard's text is pasted. */
static void clipboard_paste(app *a) {
    tui_clip c;
    switch (tui_clipboard_read(&c)) {
    case TUI_CLIP_FILES: {
        const char *cur = tui_editor_text(a->ed);
        size_t at = tui_editor_cursor(a->ed), n = strlen(c.text);
        char *t;
        int lead = at > 0 && !isspace((unsigned char)cur[at - 1]), trail = cur[at] && !isspace((unsigned char)cur[at]);
        for (const char *q = c.text; *q; q++) {
            if (*q != '\n' && iscntrl((unsigned char)*q)) {
                paste_notice_err(a, "Clipboard file path contains control characters");
                tui_clip_free(&c);
                return;
            }
        }
        if (try_attach_image_paths(a, c.text, n, 1)) {
            break;
        }
        if ((t = malloc(n + 3)) != NULL) {
            (void)snprintf(t, n + 3, "%s%s%s", lead ? " " : "", c.text, trail ? " " : "");
            paste_into_editor(a, t, strlen(t));
            free(t);
        }
        break;
    }
    case TUI_CLIP_IMAGE:
        (void)attach_image_bytes(a, c.image, c.image_len);
        c.image = NULL; /* attach_image_bytes owns or frees it */
        break;
    case TUI_CLIP_TEXT:
        if (!try_attach_image_paths(a, c.text, strlen(c.text), 0)) {
            paste_into_editor(a, c.text, strlen(c.text));
        }
        break;
    default:
        break;
    }
    tui_clip_free(&c);
}

/* ---- the settings panel (tui/panel.h) ------------------------------------------ */

/* A change to a setting the interface applies at once: made in the panel or, while it is open, elsewhere. */
static void stg_apply(app *a, const tui_setting *was, const tui_setting *now) {
    const char *id = now->id, *v = now->value;
    if (was && strcmp(was->value, now->value) == 0) {
        return;
    }
    if (strcmp(id, "hideThinking") == 0) {
        int hide = strcmp(v, "true") == 0;
        if (hide != a->hide_thinking) {
            a->hide_thinking = hide;
            redraw_transcript(a);
        }
    } else if (strcmp(id, "tuiMode") == 0) {
        int full = strcmp(v, "fullscreen") == 0;
        if (full != tui_render_is_fullscreen(a->r)) {
            size_t was_cols = tui_render_content_cols(a->r);
            (void)tui_render_fullscreen(a->r, full, a->cols, a->rows);
            sync_image_opts(a);
            if (tui_transcript_has_images(a->tr) || tui_render_content_cols(a->r) != was_cols) {
                redraw_transcript(a);
            }
            (void)snprintf(a->status, sizeof a->status, "TUI mode: %s", full ? "fullscreen" : "regular");
        }
    } else if (strcmp(id, "theme") == 0) {
        if (!a->theme_cli[0]) {
            theme_use(a, v);
            redraw_transcript(a); /* what is on screen takes the new colours too */
        }
    } else if (strcmp(id, "mouse") == 0) {
        (void)mouse_apply(a);
    } else if (strcmp(id, "hyperlinks") == 0 || strncmp(id, "fullscreen", 10) == 0) {
        size_t was_cols = tui_render_content_cols(a->r);
        fs_apply(a);
        if (tui_render_content_cols(a->r) != was_cols) {
            redraw_transcript(a);
        }
    } else if (strcmp(id, "defaultThinkingLevel") == 0) {
        a->lvl_for[0] = '\0'; /* worked out again for the model */
    } else if (strcmp(id, "enableSkillCommands") == 0) {
        a->skill_commands = strcmp(v, "false") != 0;
    } else if (strcmp(id, "terminal.showTerminalProgress") == 0) {
        a->show_progress = strcmp(v, "true") == 0;
        sync_progress(a);
    } else if (strcmp(id, "terminal.showImages") == 0) {
        int show = strcmp(v, "false") != 0;
        if (show != a->show_images) {
            a->show_images = show;
            sync_image_opts(a);
            redraw_transcript(a);
        }
    }
}

/* Reads the list again (only when it changed, unless all): applies what changed, and tells an open field
 * when its setting changed under it. */
static void stg_load(app *a, int all) {
    char members[64] = "", *data;
    tui_settings fresh = {NULL, 0, -1};
    int rc;
    if (!all && a->sp.l.version >= 0) {
        (void)snprintf(members, sizeof members, "\"since\":%lld", a->sp.l.version);
    }
    a->sp.at = now_ms();
    data = cl_ask("get_settings", members, NULL, 0);
    rc = tui_settings_parse(data, &fresh);
    free(data);
    if (rc != 0) {
        return;
    }
    for (size_t i = 0; i < fresh.n; i++) {
        tui_setting *s = &fresh.s[i];
        const tui_setting *was = tui_settings_get(&a->sp.l, s->id);
        if (strcmp(s->id, "defaultModel") == 0 && !s->value[0] && a->default_model[0]) { /* pic's own, named */
            free(s->value);
            s->value = strdup(a->default_model);
            if (!s->value) {
                tui_settings_free(&fresh);
                return;
            }
        }
        if (a->sp.l.n) {
            stg_apply(a, was, s);
        }
        if (a->sp.p.field && was && strcmp(s->id, a->sp.p.sel) == 0 && strcmp(was->value, s->value) != 0) {
            char shown[200];
            tui_setting_shown(s, shown, sizeof shown);
            (void)snprintf(a->sp.p.note, sizeof a->sp.p.note, "changed elsewhere to %s; enter saves yours", shown);
            a->sp.p.note_err = 0;
        }
    }
    tui_settings_free(&a->sp.l);
    a->sp.l = fresh;
}

/* Opens the panel on row ID (NULL: where it was last), over whatever is open; nothing under it changes. */
static void stg_open(app *a, const char *id) {
    char sel[64];
    (void)snprintf(sel, sizeof sel, "%s", id ? id : a->sp.p.sel);
    tui_settings_free(&a->sp.l);
    a->sp.l.version = -1;
    memset(&a->sp.p, 0, sizeof a->sp.p);
    stg_load(a, 1);
    if (!a->sp.l.n) {
        notice(a, RED, "the settings could not be read");
        return;
    }
    tui_panel_select(&a->sp.p, &a->sp.l, sel);
    a->sp.on = 1;
}

static void stg_close(app *a) {
    a->sp.on = 0;
    a->sp.p.field = 0;
    a->sp.p.filter[0] = '\0';
    a->sp.p.note[0] = '\0';
    tui_settings_free(&a->sp.l);
}

/* Saves ID (VALUE NULL: back to the default) and shows what a re-read gives, never what was hoped. */
static void stg_save(app *a, const char *id, const char *value) {
    char err[300] = "", *k = cl_member("key", id), *v = cl_member("value", value), *members = NULL, *data = NULL;
    if (strcmp(id, "scopedModels") == 0 && !value) { /* its patterns are kept on their own */
        data = cl_scoped_set(NULL, 0) == 0 ? strdup("null") : NULL;
        (void)snprintf(err, sizeof err, "could not clear the scoped models");
    } else if (k && v && (members = malloc(strlen(k) + strlen(v) + 2)) != NULL) {
        (void)snprintf(members, strlen(k) + strlen(v) + 2, "%s,%s", k, v);
        if (strcmp(id, "theme") == 0) {
            a->theme_cli[0] = '\0'; /* a theme chosen here outlasts --theme */
        }
        data = cl_ask("set_setting", members, err, sizeof err);
    }
    if (data) {
        a->sp.p.field = 0;
        a->sp.p.note[0] = '\0';
    } else {
        (void)snprintf(a->sp.p.note, sizeof a->sp.p.note, "not saved: %s", err[0] ? err : "pic could not answer");
        a->sp.p.note_err = 1;
    }
    free(data);
    free(members);
    free(k);
    free(v);
    stg_load(a, 0);
}

/* A row whose value is chosen in a picker of its own: the panel closes for it, and comes back on that row
 * when the picker closes (stg_tick). */
static void stg_pick(app *a, const char *id) {
    (void)snprintf(a->sp.back, sizeof a->sp.back, "%s", id);
    stg_close(a);
    if (strcmp(id, "defaultModel") == 0) {
        notice(a, DIM, remember_model() ? "pick a model; new conversations start on the one you last chose"
                                       : "pick a model; ctrl+s in the picker saves it as the default");
        open_models(a, NULL);
    } else if (strcmp(id, "scopedModels") == 0) {
        scoped_open(a);
    } else if (strcmp(id, "theme") == 0) {
        theme_open(a);
    } else {
        a->sp.back[0] = '\0';
    }
}

/* Every key and paste while the panel is open, as decoded: none reaches the editor, a picker or the
 * running request. Esc and Ctrl+C close it and never interrupt. */
static void stg_key(app *a, const tui_key *k) {
    tui_panel_act act;
    a->esc_at = 0;
    a->ctrl_c_at = 0;
    if (k->kind == TUI_KEY_MOUSE) { /* the wheel moves the selection and a click selects, on the panel only */
        int line, col, hit = tui_render_hit(a->r, k->mx, k->my, &line, &col);
        if (hit == TUI_HIT_VIEW) {
            return; /* a click outside does nothing; the selection behind stays */
        }
        if (k->mouse == TUI_MOUSE_WHEEL) {
            tui_key step = {.kind = k->button < 0 ? TUI_KEY_UP : TUI_KEY_DOWN};
            (void)tui_panel_key(&a->sp.p, &a->sp.l, &step, &act);
        } else if (k->mouse == TUI_MOUSE_PRESS && k->button == 0 && line >= 0) {
            (void)tui_panel_click(&a->sp.p, &a->sp.l, (size_t)line);
        }
        return;
    }
    if (a->km && tui_keymap_has(a->km, "app.settings.open", k)) {
        stg_close(a);
        return;
    }
    (void)tui_panel_key(&a->sp.p, &a->sp.l, k, &act);
    switch (act.what) {
    case TUI_PANEL_CLOSE: stg_close(a); break;
    case TUI_PANEL_SET: stg_save(a, act.id, act.value); break;
    case TUI_PANEL_RESET: stg_save(a, act.id, NULL); break;
    case TUI_PANEL_PICK: stg_pick(a, act.id); break;
    default: break;
    }
}

/* Each turn of the loop: the open panel re-reads a changed list; a picker it opened, once closed, gives the
 * panel back. */
static void stg_tick(app *a) {
    if (a->sp.on && now_ms() - a->sp.at >= STG_POLL_MS) {
        stg_load(a, 0);
    }
    if (!a->sp.on && a->sp.back[0] && !a->mp_open && !a->ov && !a->ep && !a->lg) {
        char id[64];
        (void)snprintf(id, sizeof id, "%s", a->sp.back);
        a->sp.back[0] = '\0';
        stg_open(a, id);
    }
}

/* ---- Ctrl+R: reverse search through the prompt history ---------------------- */

static void hs_find(app *a, long from) {
    long at = tui_editor_history_find(a->ed, a->hs.q, from);
    a->hs.fail = at < 0;
    if (at >= 0) {
        a->hs.at = at;
    }
}

static void hs_open(app *a) {
    a->hs.on = 1;
    a->hs.q[0] = '\0';
    a->hs.at = -1;
    hs_find(a, -1);
    a->hs.fail = 0;
}

/* Readline's keys: typing filters, Ctrl+R again goes to an older match, Enter accepts the entry into the
 * editor (it is not sent), Esc or Ctrl+C cancels. Cursor and Tab keys accept it and then act on the editor.
 * 1 when the key was used here. */
static int hs_key(app *a, const tui_key *k) {
    size_t n = strlen(a->hs.q);
    switch (k->kind) {
    case TUI_KEY_CHAR:
        if (n + strlen(k->text) < sizeof a->hs.q) {
            (void)snprintf(a->hs.q + n, sizeof a->hs.q - n, "%s", k->text);
            hs_find(a, a->hs.at);
        }
        return 1;
    case TUI_KEY_PASTE:
        for (size_t i = 0; i < k->paste_len && n + 1 < sizeof a->hs.q; i++) {
            a->hs.q[n++] = k->paste[i] == '\n' || k->paste[i] == '\t' ? ' ' : k->paste[i];
        }
        a->hs.q[n] = '\0';
        hs_find(a, a->hs.at);
        return 1;
    case TUI_KEY_BACKSPACE:
    case TUI_KEY_KILL_START:
    case TUI_KEY_DELETE_WORD:
        (void)tui_filter_edit(a->hs.q, sizeof a->hs.q, k); /* the keys every filter shares */
        hs_find(a, -1);
        return 1;
    case TUI_KEY_ACTION:
        if (k->action == TUI_ACT_HISTORY_SEARCH) { /* older */
            long at = a->hs.at >= 0 ? tui_editor_history_find(a->ed, a->hs.q, a->hs.at - 1) : -1;
            a->hs.fail = at < 0 || a->hs.at < 1;
            if (!a->hs.fail) {
                a->hs.at = at;
            }
        }
        return 1;
    case TUI_KEY_ENTER:
        a->hs.on = 0;
        if (a->hs.at >= 0) {
            tui_editor_set(a->ed, tui_editor_history_at(a->ed, (size_t)a->hs.at));
        }
        return 1;
    case TUI_KEY_ESC:
    case TUI_KEY_CTRL_C:
        a->hs.on = 0;
        return 1;
    case TUI_KEY_LEFT:
    case TUI_KEY_RIGHT:
    case TUI_KEY_HOME:
    case TUI_KEY_END:
    case TUI_KEY_TAB:
        a->hs.on = 0;
        if (a->hs.at >= 0) {
            tui_editor_set(a->ed, tui_editor_history_at(a->ed, (size_t)a->hs.at));
        }
        return 0;
    default:
        return 1;
    }
}

/* ---- the transcript search (Pi's tui.altScreen.search*) ----------------------- */

/* While the search box is open it has the keyboard, as Pi's focused overlay does: the search keys, text
 * and cursor editing for the query, and the viewport's scroll keys; everything else is dropped. Wheel and
 * mouse go on. Runs on the key as decoded, before the keybindings turn it into what the editor wants
 * (Enter, Escape). 1 when used. */
static int search_key(app *a, tui_key *k) {
    if (k->kind == TUI_KEY_MOUSE) {
        return 0;
    }
    if (a->km && tui_keymap_has(a->km, "tui.altScreen.search", k)) {
        tui_render_search_close(a->r);
        return 1;
    }
    if (a->km ? tui_keymap_has(a->km, "tui.altScreen.searchNext", k) : k->kind == TUI_KEY_ENTER) {
        tui_render_search_step(a->r, 1);
        return 1;
    }
    if (a->km && tui_keymap_has(a->km, "tui.altScreen.searchPrevious", k)) {
        tui_render_search_step(a->r, -1);
        return 1;
    }
    if (a->km ? tui_keymap_has(a->km, "tui.altScreen.searchClose", k) : k->kind == TUI_KEY_ESC) {
        tui_render_search_close(a->r);
        return 1;
    }
    if (tui_render_search_key(a->r, k)) {
        return 1;
    }
    if (!a->km || tui_keymap_apply(a->km, k)) {
        (void)scroll_key(a, k);
    }
    return 1;
}

static void on_key(app *a, tui_key *k) {
    int follow_next = 0;
    tui_key enter = {.kind = TUI_KEY_ENTER};
    if (k->kind == TUI_KEY_MOUSE) {
        app_on_mouse(a, k);
        return;
    }
    if (a->hs.on && hs_key(a, k)) {
        return;
    }
    if (a->lg) {
        a->esc_at = 0; /* an Esc here cancels; it never starts an Esc Esc */
        login_key_in(a, k);
        return;
    }
    if (a->ep) {
        a->esc_at = 0;
        ep_key_in(a, k);
        return;
    }
    if (a->ov) {
        a->esc_at = 0;
        overlay_key(a, k);
        return;
    }
    if (a->branch_custom && k->kind == TUI_KEY_ESC) { /* Pi: back to "Summarize branch?" */
        a->branch_custom = 0;
        summary_open(a);
        return;
    }
    if (a->picking) {
        int mode = a->pick_archived ? LIST_ARCHIVED : a->pick_trash ? LIST_TRASH : LIST_RESUME;
        if (a->pick_filtering && k->kind == TUI_KEY_CHAR && strlen(a->pick_filter) + strlen(k->text) < sizeof a->pick_filter) {
            (void)strcat(a->pick_filter, k->text); /* everything typed goes to the search */
            open_list(a, mode);
        } else if (a->pick_filtering && (k->kind == TUI_KEY_BACKSPACE || k->kind == TUI_KEY_DELETE)) {
            size_t len = strlen(a->pick_filter);
            while (len > 0 && ((unsigned char)a->pick_filter[len - 1] & 0xC0) == 0x80) {
                len--;
            }
            if (len > 0) {
                a->pick_filter[len - 1] = '\0';
            } else {
                a->pick_filtering = 0;
            }
            open_list(a, mode);
        } else if (k->kind == TUI_KEY_UP && a->pick_at > 0) {
            a->pick_at--;
        } else if (k->kind == TUI_KEY_DOWN && a->pick_at + 1 < a->npick) {
            a->pick_at++;
        } else if (k->kind == TUI_KEY_ENTER && a->npick > 0) {
            char *id = strdup(a->pick_ids[a->pick_at]), *ws = a->pick_ws && a->pick_ws[a->pick_at] ? strdup(a->pick_ws[a->pick_at]) : NULL;
            int trash = a->pick_trash;
            int is_portal = a->pick_portal && a->pick_portal[a->pick_at];
            pick_close(a);
            if (id && ws) { /* another folder's: this pic is bound to its own */
                notice(a, DIM, "That conversation is in %s: cd there and run\n  pic tui --session %s", ws, id);
            } else if (id && trash) {
                trash_restore(a, id);
            } else if (id && is_portal) {
                (void)portal_open(a, id, 0);
            } else if (id) {
                resume(a, id);
            }
            free(id);
            free(ws);
        } else if (k->kind == TUI_KEY_ESC && (a->pick_filtering || a->pick_filter[0])) { /* the search first, then the picker */
            a->pick_filter[0] = '\0';
            a->pick_filtering = 0;
            open_list(a, mode);
        } else if (k->kind == TUI_KEY_ESC || k->kind == TUI_KEY_CTRL_C) {
            pick_close(a);
        } else if (!a->pick_filtering && k->kind == TUI_KEY_CHAR && strcmp(k->text, "/") == 0) {
            a->pick_filtering = 1;
        } else if (!a->pick_filtering && !a->pick_trash && !a->pick_archived && k->kind == TUI_KEY_TAB) {
            a->pick_all = !a->pick_all;
            free(a->pick_all_cache);
            a->pick_all_cache = NULL;
            open_list(a, LIST_RESUME);
        } else if (a->pick_all) {
            /* the other folders' list takes no delete, archive or mark */
        } else if (!a->pick_trash && k->kind == TUI_KEY_CHAR && strcmp(k->text, "a") == 0) {
            pick_archive(a);
        } else if (!a->pick_trash && !a->pick_archived && k->kind == TUI_KEY_CHAR && strcmp(k->text, " ") == 0 && a->pick_mark) {
            if (!(a->pick_portal && a->pick_portal[a->pick_at])) {
                a->pick_mark[a->pick_at] = !a->pick_mark[a->pick_at];
            }
            if (a->pick_at + 1 < a->npick) {
                a->pick_at++;
            }
        } else if (!a->pick_trash && !a->pick_archived &&
                   ((k->kind == TUI_KEY_CHAR && strcmp(k->text, "d") == 0) || k->kind == TUI_KEY_DELETE ||
                    k->kind == TUI_KEY_BACKSPACE)) {
            pick_delete(a);
        } else if (!a->pick_trash && !a->pick_archived && k->kind == TUI_KEY_CHAR && strcmp(k->text, "u") == 0) {
            pick_restore(a);
        }
        return;
    }
    if (k->kind != TUI_KEY_CTRL_C) {
        a->ctrl_c_at = 0;
    }
    if (k->kind != TUI_KEY_CTRL_D) {
        a->d_at = 0;
    }
    if (k->kind != TUI_KEY_ESC) {
        a->esc_at = 0;
    }
    if (menu_key(a, k) || scroll_key(a, k)) {
        return;
    }
    if ((k->kind == TUI_KEY_CHAR || k->kind == TUI_KEY_ENTER || k->kind == TUI_KEY_PASTE) && tui_render_scrolled(a->r)) {
        (void)tui_render_edge(a->r, 1); /* typing while scrolled up follows the end again (Claude Code's send does too) */
    }
    if (a->pt.on && portal_handle_key(a, k)) {
        return;
    }
    if (a->kp.on && !a->unfinished[0]) { /* its request went another way (dropped, resumed, another conversation) */
        a->kp.on = 0;
        a->kp.wait_until = 0;
    }
    if (!a->pt.on && a->kp.on && !a->working && !a->bash.running && tui_editor_empty(a->ed) && kp_key(a, k)) {
        return;
    }
    if (!a->pt.on && a->unfinished[0] && !a->working && !a->bash.running && tui_editor_empty(a->ed) &&
        (k->kind == TUI_KEY_ENTER || k->kind == TUI_KEY_ESC)) {
        if (k->kind == TUI_KEY_ENTER) {
            resume_unfinished(a);
        } else {
            (void)drop_unfinished(a);
        }
        return;
    }
    if (k->kind == TUI_KEY_CTRL_HOME || k->kind == TUI_KEY_CTRL_END) { /* regular mode: Home and End, as before */
        k->kind = k->kind == TUI_KEY_CTRL_HOME ? TUI_KEY_HOME : TUI_KEY_END;
    }
    switch (k->kind) {
    case TUI_KEY_CTRL_C:
        if (!a->pt.on && a->working && !a->interrupted) { /* Claude Code: Ctrl+C interrupts a running reply; again, it exits */
            tui_key esc = {.kind = TUI_KEY_ESC};
            on_key(a, &esc);
            a->ctrl_c_at = now_ms();
            flash_for(a, "press ctrl+c again to quit", QUIT_WINDOW_MS);
            return;
        }
        if (!tui_editor_empty(a->ed)) {
            clear_draft(a);
        } else if (a->ctrl_c_at && now_ms() - a->ctrl_c_at < QUIT_WINDOW_MS) {
            a->quit = 1;
        } else {
            a->ctrl_c_at = now_ms();
            flash_for(a, "press ctrl+c again to quit", QUIT_WINDOW_MS);
        }
        return;
    case TUI_KEY_CTRL_D:
        if (tui_editor_empty(a->ed)) { /* Claude Code: a second press within QUIT_WINDOW_MS */
            long now = now_ms();
            if (a->d_at && now - a->d_at < QUIT_WINDOW_MS) {
                a->quit = 1;
            } else {
                a->d_at = now;
                flash_for(a, "press ctrl+d again to exit", QUIT_WINDOW_MS);
            }
        } else { /* Pi: delete the character under the cursor */
            tui_key del = {.kind = TUI_KEY_DELETE};
            (void)tui_editor_key(a->ed, &del);
        }
        return;
    case TUI_KEY_ESC: {
        const char *cur = tui_editor_text(a->ed);
        if (a->working) { /* interrupt: queued messages come back to the editor, as Pi does */
            dequeue(a, 0);
            if (!a->interrupted) {
                a->interrupted = 1;
                a->stop_at = now_ms();
                a->stop_level = 1;
                /* Pi's abort over the pipe; the signals are the fallback for a child that takes none. */
                if (send_command(a, "{\"id\":\"esc\",\"type\":\"abort\"}") == 0) {
                    a->abort_sent = 1;
                } else {
                    (void)kill(a->run.pid, SIGINT);
                }
            } else if (a->abort_sent) { /* Esc again: the signal */
                a->abort_sent = 0;
                a->stop_at = now_ms();
                (void)kill(a->run.pid, SIGINT);
            } else if (a->stop_level < 3) { /* and again: harder */
                a->stop_level++;
                (void)kill(a->run.pid, a->stop_level == 2 ? SIGTERM : SIGKILL);
            }
        } else if (a->bash.running) {
            bash_cancel(a);
        } else if (a->ext_running && !cur[strspn(cur, " \t\n")]) { /* a request from elsewhere: abort it */
            (void)ext_send(a, "abort", NULL);
        } else if (cur[strspn(cur, " \t")] == '!') { /* bash mode: Esc clears the line */
            tui_editor_clear(a->ed);
        } else if (cur[strspn(cur, " \t\n")]) { /* Claude Code: Esc Esc clears the draft */
            long now = now_ms();
            if (a->esc_at && now - a->esc_at < 500) {
                a->esc_at = 0;
                clear_draft(a);
            } else {
                a->esc_at = now;
            }
        } else { /* Esc Esc on an empty editor: /rewind (Claude Code's), or Pi's doubleEscapeAction */
            long now = now_ms();
            if (a->esc_at && now - a->esc_at < 500) {
                char *v = cl_setting("doubleEscapeAction"), cmd[16];
                a->esc_at = 0;
                (void)snprintf(cmd, sizeof cmd, "/%s",
                               v && (strcmp(v, "tree") == 0 || strcmp(v, "fork") == 0 || strcmp(v, "none") == 0) ? v : "rewind");
                free(v);
                if (strcmp(cmd, "/none") != 0) {
                    app_command(a, cmd);
                }
            } else {
                a->esc_at = now;
            }
        }
        return;
    }
    case TUI_KEY_UP: { /* Claude Code: Up from the first line pulls queued messages back into the editor */
        const char *t = tui_editor_text(a->ed);
        size_t c = tui_editor_cursor(a->ed);
        if (!a->pt.on && a->working && a->nsteer + a->nfollow + a->nqueue + a->nsent > 0 && !memchr(t, '\n', c)) {
            dequeue(a, 1);
            return;
        }
        break;
    }
    case TUI_KEY_ALT_UP: /* Pi's app.message.dequeue */
        if (!a->pt.on) {
            dequeue(a, 1);
        }
        return;
    case TUI_KEY_CTRL_G:
        if (!a->pt.on && a->ag.hud_n > 0 && tui_editor_empty(a->ed)) {
            int perm_idx = -1, perm_cnt = 0;
            for (int i = 0; i < a->ag.hud_n; i++) {
                if (strcmp(a->ag.hud[i].state, "requires_action") == 0) {
                    perm_idx = i;
                    perm_cnt++;
                }
            }
            if (perm_cnt == 1) {
                char sid[65];
                (void)snprintf(sid, sizeof sid, "%s", a->ag.hud[perm_idx].id);
                (void)portal_open(a, sid, 0);
            } else if (a->ag.hud_n == 1) {
                char sid[65];
                (void)snprintf(sid, sizeof sid, "%s", a->ag.hud[0].id);
                (void)portal_open(a, sid, 0);
            } else {
                ag_open(a);
            }
            return;
        }
        external_editor(a);
        return;
    case TUI_KEY_CTRL_Z:
        suspend_ui(a);
        return;
    case TUI_KEY_CTRL_X: /* Pi's app.message.copy: the selection when it is not copied on select */
        if (tui_render_is_fullscreen(a->r) && !a->copy_on_select && copy_selection(a)) {
            return;
        }
        copy_last(a);
        return;
    case TUI_KEY_CTRL_L: /* Pi's model picker key; while a reply runs it applies from the next request */
        open_models(a, NULL);
        return;
    case TUI_KEY_CTRL_P:
        cycle_model(a, 1);
        return;
    case TUI_KEY_CTRL_P_BACK: /* Shift+Ctrl+P: the previous model */
        cycle_model(a, -1);
        return;
    case TUI_KEY_CTRL_T: /* Pi's toggle for thinking blocks, saved as hideThinking */
        a->hide_thinking = !thinking_hidden(a);
        (void)cl_setting_set("hideThinking", a->hide_thinking ? "true" : "false");
        redraw_transcript(a);
        if (a->pt.on) {
            pt_notice(a, DIM, "thinking blocks: %s", a->hide_thinking ? "hidden" : "visible");
        } else {
            notice(a, DIM, "thinking blocks: %s", a->hide_thinking ? "hidden" : "visible");
        }
        return;
    case TUI_KEY_BACKTAB: /* Pi's thinking level key */
        cycle_level(a);
        return;
    case TUI_KEY_CTRL_O:
        a->expand_tools = !a->expand_tools;
        redraw_transcript(a);
        return;
    case TUI_KEY_CTRL_S: /* Pi's app.thinking.save */
        ensure_level(a);
        if (a->nlvl > 1 && cl_setting_set("defaultThinkingLevel", a->level) == 0) {
            if (a->pt.on) {
                pt_notice(a, DIM, "saved thinking level: %s", a->level);
            } else {
                notice(a, DIM, "saved thinking level: %s", a->level);
            }
        }
        return;
    case TUI_KEY_ACTION: { /* Pi's app.session.* actions run their slash commands */
        static const char *const cmds[] = {NULL, "/new", "/tree", "/fork", "/resume"};
        if (k->action == TUI_ACT_REDRAW) {
            tui_render_invalidate(a->r);
            return;
        }
        if (k->action == TUI_ACT_HISTORY_SEARCH) {
            hs_open(a);
            return;
        }
        if (k->action == TUI_ACT_CREDENTIAL_SELECT) { /* pic's: /auth, bound to no key by default */
            au_open(a, NULL);
            return;
        }
        if (k->action == TUI_ACT_SEARCH_TOGGLE) { /* Pi's alt-screen search: fullscreen only */
            (void)tui_render_search_toggle(a->r);
            return;
        }
        if (k->action >= TUI_ACT_SEARCH_NEXT && k->action <= TUI_ACT_SEARCH_CLOSE) { /* a key bound to one of them alone */
            if (k->action == TUI_ACT_SEARCH_CLOSE) {
                tui_render_search_close(a->r);
            } else {
                tui_render_search_step(a->r, k->action == TUI_ACT_SEARCH_NEXT ? 1 : -1);
            }
            return;
        }
        if (k->action == TUI_ACT_SETTINGS_OPEN) { /* the loop opens it first; a key bound here alone */
            stg_open(a, NULL);
            return;
        }
        if (k->action == TUI_ACT_MOUSE_TOGGLE) { /* pic's alt+m */
            mouse_set(a, -1);
            return;
        }
        if (k->action >= TUI_ACT_SESSION_NEW && k->action <= TUI_ACT_SESSION_RESUME) {
            char cmd[16];
            (void)snprintf(cmd, sizeof cmd, "%s", cmds[k->action]);
            app_command(a, cmd);
        }
        return;
    }
    case TUI_KEY_CTRL_V:
        clipboard_paste(a);
        return;
    case TUI_KEY_PASTE:
        if (k->paste_len == 0) {
            clipboard_paste(a);
            return;
        }
        if (k->paste && try_attach_image_paths(a, k->paste, k->paste_len, 0)) {
            return;
        }
        break;
    default:
        break;
    }
    if (k->kind == TUI_KEY_ENTER) { /* Claude Code: a backslash then Enter is a newline */
        const char *t = tui_editor_text(a->ed);
        size_t c = tui_editor_cursor(a->ed);
        if (c > 0 && t[c - 1] == '\\' && c == strlen(t)) {
            tui_key bs = {.kind = TUI_KEY_BACKSPACE}, nl = {.kind = TUI_KEY_NEWLINE};
            (void)tui_editor_key(a->ed, &bs);
            (void)tui_editor_key(a->ed, &nl);
            return;
        }
    }
    if (k->kind == TUI_KEY_ALT_ENTER) { /* Pi's app.message.followUp: Enter's twin that queues a follow-up */
        follow_next = 1;
        k = &enter;
    }
    /* the newest history entry before this key: a submit that adds the same text is told by it, even
     * when a full history evicts one entry as it adds */
    size_t hist_n = tui_editor_history_count(a->ed);
    unsigned long long hist_prev = hist_n && (k->kind == TUI_KEY_ENTER || k->kind == TUI_KEY_ALT_ENTER) ?
                                       text_hash(tui_editor_history_at(a->ed, hist_n - 1)) : 0;
    if (tui_editor_key(a->ed, k) == TUI_EDIT_SUBMIT) {
        tui_attachment *images = NULL;
        size_t nimages = 0;
        char *msg;
        /* Images go with the message, to a request or to the running one as a steer or follow-up;
         * the queues keep only text, so they wait (the editor is left as it is). */
        if (!a->pt.on && tui_editor_attached(a->ed) > 0 &&
            (a->bash.running ||
             (a->working && (a->interrupted || a->finishing || a->nsent + a->nsteer + a->nfollow >= MAX_QUEUED)))) {
            notice(a, RED, "images cannot be queued: send this once the reply has ended");
            return;
        }
        msg = tui_editor_take_attached(a->ed, &images, &nimages);
        if (msg && nimages == 0 && pic_cred_keyshaped(msg)) {
            int again = a->key_held && strcmp(a->key_held, msg) == 0;
            if (a->key_held) {
                pic_cred_wipe(a->key_held, strlen(a->key_held));
                free(a->key_held);
                a->key_held = NULL;
            }
            if (!again) { /* a key sent as a message goes to the provider and into the journal and the title */
                a->key_held = strdup(msg);
                { /* Up must not bring the key back: it was added if the newest entry is it and was not before */
                    size_t n = tui_editor_history_count(a->ed);
                    if (n && strcmp(tui_editor_history_at(a->ed, n - 1), msg) == 0 && hist_prev != text_hash(msg)) {
                        tui_editor_history_drop_last(a->ed);
                    }
                }
                tui_editor_set(a->ed, msg);
                notice(a, DIM, "This looks like an API key: /login stores it; Enter again sends it as a message.");
                pic_cred_wipe(msg, strlen(msg));
                free(msg);
                msg = NULL;
            }
        }
        if (msg) {
            if (a->status[0] && !a->working) {
                a->status[0] = '\0';
            }
            (void)tui_render_edge(a->r, 1); /* sending a message follows the end again */
            if (a->pt.on) {
                portal_submit(a, msg, follow_next, images, nimages);
            } else {
                submit_mode(a, msg, follow_next, images, nimages);
            }
        }
        for (size_t i = 0; i < nimages; i++) {
            free(images[i].data);
        }
        free(images);
        free(msg);
    }
}

/* ---- the startup header --------------------------------------------------- */

/* A path as Pi lists it: relative to the workspace when inside it, else with
 * the home directory as "~". */
static void short_path(const char *real_ws, const char *p, char *out, size_t cap) {
    const char *home = getenv("HOME");
    size_t wl = strlen(real_ws), hl = home ? strlen(home) : 0;
    if (strncmp(p, real_ws, wl) == 0 && p[wl] == '/') {
        (void)snprintf(out, cap, "%s", p + wl + 1);
    } else if (hl > 1 && strncmp(p, home, hl) == 0 && p[hl] == '/') {
        (void)snprintf(out, cap, "~%s", p + hl);
    } else {
        (void)snprintf(out, cap, "%s", p);
    }
}

static void add_section(app *a, const char *name, char **items, size_t n, int sort) {
    tui_lines l = {NULL, 0, 0};
    if (n == 0) {
        return;
    }
    (void)tui_loaded_section(name, (const char *const *)items, n, sort, transcript_cols(a), &l);
    (void)tui_lines_add(&l, "", 0);
    commit_lines(a, &l);
}

/* Pi's header: the name and model, the key hints, then what was loaded: the
 * instruction files, skills and prompt templates. */
static void startup_header(app *a) {
    char hints[512], real[PATH_MAX], **items;
    tui_lines l = {NULL, 0, 0};
    char *qs = a->o->verbose ? NULL : cl_setting("quietStartup");
    int quiet_all = qs && strcmp(qs, "true") == 0;
    int quiet_details = quiet_all || (qs && strcmp(qs, "header") == 0);
    char *ctx;
    size_t n = 0, cap;
    free(qs);
    if (quiet_all) {
        return;
    }
    notice(a, BOLD, "pic %s", a->model);
    if (a->o->model_note && !a->told_model && !(a->o->resume && !a->o->model_named)) { /* resume says why, from the conversation */
        a->told_model = 1;
        notice(a, strncmp(a->o->model_note, "No key", 6) == 0 ? YELLOW : DIM, "%s", a->o->model_note);
    }
    tui_startup_hints(hints, sizeof hints);
    (void)tui_wrap(hints, strlen(hints), transcript_cols(a), &l);
    commit_lines(a, &l);
    {
        static const char help[] = "  \xe2\x80\x94  /help for all keys and commands";
        size_t hw = tui_width(help, strlen(help)), tc = transcript_cols(a);
        char fit[PATH_MAX + 8];
        /* a long workspace gives way from the left, so the line does not wrap */
        tui_fit_path(a->o->workspace, tc > hw + 8 ? tc - hw : (size_t)-1, fit, sizeof fit);
        notice(a, DIM, "%s%s", fit, help);
    }
    (void)tui_lines_add(&l, "", 0);
    commit_lines(a, &l);
    if (quiet_details) {
        return;
    }
    ctx = cl_ask("get_context_files", "", NULL, 0);
    if (!realpath(a->o->workspace, real)) {
        (void)snprintf(real, sizeof real, "%s", a->o->workspace);
    }
    {
        char *count = ctx ? cl_sql("SELECT json_array_length(?1, '$.files')", ctx, NULL) : NULL;
        cap = 16 + a->skl.n + a->tpl.n + (count ? (size_t)atoi(count) : 0);
        free(count);
    }
    items = calloc(cap, sizeof *items);
    if (!items) {
        free(ctx);
        return;
    }
    for (int i = 0; ctx && n < cap; i++) {
        char key[32], *path, shown[PATH_MAX];
        (void)snprintf(key, sizeof key, "$.files[%d]", i);
        if (!(path = cl_get(ctx, key))) {
            break;
        }
        short_path(real, path, shown, sizeof shown);
        items[n++] = strdup(shown);
        free(path);
    }
    add_section(a, "Context", items, n, 0);
    for (size_t i = 0; i < n; i++) {
        free(items[i]);
    }
    n = 0;
    for (size_t i = 0; i < a->skl.n; i++) {
        items[n++] = a->skl.v[i].name;
    }
    add_section(a, "Skills", items, n, 1);
    n = 0;
    for (size_t i = 0; i < a->tpl.n; i++) {
        char name[160];
        (void)snprintf(name, sizeof name, "/%s", a->tpl.v[i].name);
        items[n++] = strdup(name);
    }
    add_section(a, "Prompts", items, n, 1);
    for (size_t i = 0; i < n; i++) {
        free(items[i]);
    }
    free(items);
    free(ctx);
}

/* ---- a newer pic: the notice and /restart ----------------------------------------------------
 * The file this pic started from is looked at every 30 s while idle (platform.h's file_stamp, as
 * pic remote does). A changed file that has stayed put for 2 s has been installed, not just
 * written: the footer says so for good. /restart ends this loop when no reply is running and
 * starts the file again on this conversation, handing the credential store's key over. */

#define UP_EVERY_MS 30000
#define UP_SETTLE_MS 2000
#define UP_DRAFT_MAX 16384 /* a longer draft is left behind, not carried in the environment */

static long up_ms(long normal) {
#ifdef PIC_FAULTS
    const char *v = getenv("PIC_TEST_UPDATE_MS"); /* the tests' seam: how often, and how long a file must stay put */
    if (v && *v) {
        return atol(v);
    }
#endif
    return normal;
}

static void up_start(app *a) {
    const pic_platform *p = pic_platform_get();
    if (p->self_path && p->file_stamp && p->self_path(a->up_exe, sizeof a->up_exe) == 0 &&
        p->file_stamp(a->up_exe, a->up_stamp, sizeof a->up_stamp) == 0) {
        a->up_next = now_ms() + up_ms(UP_EVERY_MS);
        a->up_kick = now_ms() + 5000; /* a few seconds after the screen is up */
        return;
    }
    a->up_exe[0] = a->up_stamp[0] = '\0'; /* no way to tell: nothing to watch */
}

/* pic update --auto, detached (a grandchild, so nothing is left to reap): it pulls trunk, builds, tests and
 * installs over this file when it is green. It decides for itself whether autoUpdate, offline or the last
 * look says to do nothing; started now and every ten minutes. */
static void up_kick(app *a) {
    pid_t pid;
    if (a->o->offline || getenv("PIC_NO_AUTO_UPDATE")) { /* offline, or the tests' seam: no clone or build */
        return;
    }
    a->up_kick = now_ms() + 600000;
    pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            int dn = open("/dev/null", O_RDWR);
            const char *argv[] = {a->o->self, "update", "--auto", NULL};
            (void)setsid();
            if (dn >= 0) {
                (void)dup2(dn, 0);
                (void)dup2(dn, 1);
                (void)dup2(dn, 2);
            }
            execv(a->o->self, (char *const *)(void *)(uintptr_t)argv);
        }
        _exit(0);
    }
    if (pid > 0) {
        (void)waitpid(pid, NULL, 0);
    }
}

static void up_tick(app *a) {
    char now[128];
    long t;
    if (a->up_kick && now_ms() >= a->up_kick && !a->working && !a->bash.running) {
        up_kick(a);
    }
    if (!a->up_stamp[0] || a->up_ready || a->working || a->bash.running || (t = now_ms()) < a->up_next) {
        return;
    }
    a->up_next = t + up_ms(UP_EVERY_MS);
    if (pic_platform_get()->file_stamp(a->up_exe, now, sizeof now) != 0 || strcmp(now, a->up_stamp) == 0 ||
        access(a->up_exe, X_OK) != 0) {
        a->up_seen[0] = '\0';
        return;
    }
    if (strcmp(now, a->up_seen) != 0) { /* new: look again once it has settled */
        (void)snprintf(a->up_seen, sizeof a->up_seen, "%s", now);
        a->up_since = t;
        a->up_next = t + up_ms(UP_SETTLE_MS);
        return;
    }
    if (t - a->up_since >= up_ms(UP_SETTLE_MS)) {
        a->up_ready = 1;
    }
}

static int portal_busy(const app *a) {
    return a->pt.on && (strcmp(a->pt.state, "running") == 0 || strcmp(a->pt.state, "requires_action") == 0 || a->pt.nqueued > 0);
}

static void up_restart_ask(app *a) {
    if (!a->up_stamp[0]) {
        if (a->pt.on) {
            pt_notice(a, RED, "/restart is not available here: this platform cannot find pic's own file");
        } else {
            notice(a, RED, "/restart is not available here: this platform cannot find pic's own file");
        }
    } else if (a->up_want) {
        if (a->pt.on) {
            pt_notice(a, DIM, "Already restarting after this reply");
        } else {
            notice(a, DIM, "Already restarting after this reply");
        }
    } else if (a->working || a->bash.running || a->nqueue || portal_busy(a)) {
        a->up_want = 1;
        if (a->pt.on) {
            pt_notice(a, DIM, "restarting after this reply");
        } else {
            notice(a, DIM, "restarting after this reply");
        }
    } else {
        a->up_want = 1;
    }
}

/* The loop's end: a restart asked for and nothing left running. */
static void up_pump(app *a) {
    if (a->up_want && !a->working && !a->bash.running && !a->nqueue && !portal_busy(a)) {
        const char *draft = a->ed ? tui_editor_text(a->ed) : NULL; /* the editor is freed before the exec */
        if (draft && *draft && strlen(draft) <= UP_DRAFT_MAX) {
            (void)setenv("PIC_RESTART_DRAFT", draft, 1);
        }
        a->restart = 1;
        a->quit = 1;
    }
}

/* Starts the file again on the conversation (the draft is already in PIC_RESTART_DRAFT), with the store's key
 * in a pipe (cred.h's pic_cred_handoff, as pic remote does). Returns only when it could not. */
static void up_exec(const app *a, const char *portal_id) {
    const pic_tui_options *o = a->o;
    size_t n = 0, cap = 36 + 2 * o->nskills + 2 * o->nprompt_templates + 2 * o->nscoped_models;
    const char **argv = malloc(cap * sizeof *argv);
    int keyfd;
    if (!argv) {
        fprintf(stderr, "pic: cannot start %s: out of memory\n", a->up_exe);
        return;
    }
    argv[n++] = a->up_exe;
    if (o->tui_mode) {
        argv[n++] = "--tui-mode";
        argv[n++] = o->tui_mode;
    }
    if (o->theme) {
        argv[n++] = "--theme";
        argv[n++] = o->theme;
    }
    if (o->offline) {
        argv[n++] = "--offline";
    }
    if (a->trust_override == 1) {
        argv[n++] = "--approve";
    } else if (a->trust_override == 0) {
        argv[n++] = "--no-approve";
    }
    if (o->no_skills) {
        argv[n++] = "--no-skills";
    }
    if (o->no_prompt_templates) {
        argv[n++] = "--no-prompt-templates";
    }
    if (o->no_context_files) {
        argv[n++] = "--no-context-files";
    }
    if (o->no_themes) {
        argv[n++] = "--no-themes";
    }
    if (o->verbose) {
        argv[n++] = "--verbose";
    }
    if (!a->conversation[0] && a->pending_name[0]) {
        argv[n++] = "--name";
        argv[n++] = a->pending_name;
    }
    for (size_t k = 0; k < o->nskills; k++) {
        argv[n++] = "--skill";
        argv[n++] = o->skills[k];
    }
    for (size_t k = 0; k < o->nprompt_templates; k++) {
        argv[n++] = "--prompt-template";
        argv[n++] = o->prompt_templates[k];
    }
    for (size_t k = 0; k < o->nscoped_models; k++) {
        argv[n++] = "--models";
        argv[n++] = o->scoped_models[k];
    }
    argv[n++] = "--db";
    argv[n++] = o->db;
    argv[n++] = "--workspace";
    argv[n++] = o->workspace;
    argv[n++] = "tui";
    if (a->conversation[0]) {
        argv[n++] = "--session";
        argv[n++] = a->conversation;
    }
    if (portal_id && *portal_id) {
        argv[n++] = "--portal";
        argv[n++] = portal_id;
    }
    argv[n] = NULL;
    if ((keyfd = pic_cred_handoff()) >= 0) {
        char num[16];
        (void)fcntl(keyfd, F_SETFD, 0);
        (void)snprintf(num, sizeof num, "%d", keyfd);
        (void)setenv("PIC_KEY_FD", num, 1);
    }
    execv(a->up_exe, (char *const *)(void *)argv);
    fprintf(stderr, "pic: cannot start %s: %s\n", a->up_exe, strerror(errno));
    free(argv);
    (void)unsetenv("PIC_KEY_FD");
    (void)unsetenv("PIC_RESTART_DRAFT");
    if (keyfd >= 0) {
        close(keyfd);
    }
}

static int latest_portal_info(char *id_out, size_t id_cap, char *parent_out, size_t parent_cap, long long *updated_out) {
    char *sdata;
    sqlite3_stmt *q = NULL;
    int found = 0;
    if (id_out && id_cap) {
        id_out[0] = '\0';
    }
    if (parent_out && parent_cap) {
        parent_out[0] = '\0';
    }
    if (updated_out) {
        *updated_out = 0;
    }
    if (!cl_db) {
        return 0;
    }
    sdata = cl_ask("get_subagents", "\"all\":true", NULL, 0);
    if (sdata &&
        sqlite3_prepare_v2(
            cl_db,
            "SELECT json_extract(value,'$.id'), coalesce(json_extract(value,'$.parentSession'),''),"
            " coalesce(json_extract(value,'$.updatedMs'),0)"
            " FROM json_each(?1, '$.subagents')"
            " WHERE json_extract(value,'$.deliverMode') = 'portal'"
            "   AND (coalesce(json_extract(value,'$.live'),0) = 1"
            "        OR coalesce(json_extract(value,'$.resumable'),0) = 1)"
            " ORDER BY coalesce(json_extract(value,'$.updatedMs'),0) DESC"
            " LIMIT 1",
            -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, sdata, -1, SQLITE_STATIC);
        if (sqlite3_step(q) == SQLITE_ROW) {
            const char *pid = (const char *)sqlite3_column_text(q, 0);
            const char *par = (const char *)sqlite3_column_text(q, 1);
            if (pid && *pid) {
                if (id_out && id_cap) {
                    (void)snprintf(id_out, id_cap, "%s", pid);
                }
                if (parent_out && parent_cap) {
                    (void)snprintf(parent_out, parent_cap, "%s", par ? par : "");
                }
                if (updated_out) {
                    *updated_out = sqlite3_column_int64(q, 2);
                }
                found = 1;
            }
        }
    }
    sqlite3_finalize(q);
    free(sdata);
    return found;
}

/* ---- main loop -------------------------------------------------------- */

int pic_tui_main(const pic_tui_options *o) {
    app a;
    int rc = 0;
    pid_t left_pid = 0; /* the request quit left running */
    char restart_portal[65] = "";
    char auto_portal[65] = "";
    char auto_portal_parent[64] = "";
    memset(&a, 0, sizeof a);
    a.o = o;
    a.trust_override = o->trust_override;
    if (o->permission_mode) {
        (void)snprintf(a.perm_next, sizeof a.perm_next, "%s", o->permission_mode);
    }
    cl_app = &a;
    a.press_x = a.press_y = -1;
    pic_cred_offer_register(NULL); /* the interface makes the offer in its own panel */
    (void)snprintf(hook_owner, sizeof hook_owner, "tui-%ld-%lld", (long)getpid(), (long long)pic_platform_get()->wall_ns());
    prepare_hook_execs(&a);
    a.run.out = a.run.err = -1;
    (void)snprintf(a.model, sizeof a.model, "%s", o->model);
    if (o->key) { /* --key: main checked that the model's provider has it */
        pic_model km;
        if (key_model_provider(a.model, a.key_run_provider, sizeof a.key_run_provider, &km) == 0) {
            (void)snprintf(a.key_run, sizeof a.key_run, "%s", o->key);
        }
    }
    (void)snprintf(a.default_model, sizeof a.default_model, "%s", o->default_model ? o->default_model : o->model);
    a.refresh.out = a.refresh.err = -1;
    a.keychk.out = a.keychk.err = -1;
    {
        char *hide = cl_setting("hideThinking");
        char *sk = cl_effective("enableSkillCommands");
        char *tp = cl_effective("terminal.showTerminalProgress");
        char *si = cl_effective("terminal.showImages");
        a.hide_thinking = hide && strcmp(hide, "true") == 0;
        a.skill_commands = !sk || strcmp(sk, "false") != 0;
        a.show_progress = tp && strcmp(tp, "true") == 0;
        a.show_images = !si || strcmp(si, "false") != 0;
        free(hide);
        free(sk);
        free(tp);
        free(si);
    }
    a.img_proto = tui_image_detect();
    tui_image_cell_px(STDOUT_FILENO, &a.cell_w, &a.cell_h);
    if (sqlite3_open(":memory:", &a.db) != SQLITE_OK ||
        sqlite3_prepare_v2(a.db, "SELECT json_extract(?1, ?2) WHERE json_valid(?1)", -1, &a.get, NULL) != SQLITE_OK ||
        !(a.r = tui_render_new(STDOUT_FILENO)) || !(a.tr = tui_transcript_new()) || !(a.ed = tui_editor_new()) ||
        !(a.keys = tui_keys_new()) ||
        pipe(wake_pipe) != 0 || tui_term_raw(STDIN_FILENO) != 0) {
        fprintf(stderr, "pic: cannot start the terminal interface\n");
        rc = 1;
        goto done;
    }
    (void)fcntl(wake_pipe[0], F_SETFL, fcntl(wake_pipe[0], F_GETFL) | O_NONBLOCK);
    (void)fcntl(wake_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(wake_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)atexit(tui_term_restore);
    probe_start(&a);
    load_templates(&a);
    if (o->theme) {
        (void)snprintf(a.theme_cli, sizeof a.theme_cli, "%s", o->theme);
    }
    keys_load(&a);
    themes_load(&a);
    (void)signal(SIGSEGV, on_crash);
    (void)signal(SIGABRT, on_crash);
    (void)signal(SIGBUS, on_crash);
    (void)signal(SIGWINCH, on_winch);
    (void)signal(SIGTERM, on_stop);
    (void)signal(SIGHUP, on_stop);
    (void)signal(SIGQUIT, on_stop);
    (void)signal(SIGPIPE, SIG_IGN);
    (void)signal(SIGINT, SIG_IGN); /* raw mode sends Ctrl+C as a key; a stray SIGINT is ignored */
    tui_term_size(STDOUT_FILENO, &a.cols, &a.rows);
    tui_image_cell_px(STDOUT_FILENO, &a.cell_w, &a.cell_h);
    fs_apply(&a);
    int mouse_left = mouse_apply(&a), full;
    {
        char *mode = o->tui_mode ? strdup(o->tui_mode) : cl_effective("tuiMode");
        const char *term = getenv("TERM");
        int dumb = term && strcmp(term, "dumb") == 0; /* no alternate screen to draw on: inline */
        full = !dumb && (!mode || strcmp(mode, "regular") != 0);
        (void)tui_render_fullscreen(a.r, full, a.cols, a.rows);
        free(mode);
    }
    sync_image_opts(&a);
    (void)tui_git_branch(o->workspace, a.branch, sizeof a.branch);
    launch_model(&a);
    {
        int start_portal = (o->harness && *o->harness) || (o->portal && *o->portal);
        char *latest_conv_id = NULL;
        long long latest_conv_ms = 0;
        if (!start_portal && o->resume && strcmp(o->resume, "latest") == 0) {
            const char *args[] = {"sessions", "--json", NULL};
            char *out = NULL;
            char pt_id[65] = "", pt_parent[64] = "";
            long long pt_ms = 0;
            if (run_sync(&a, args, &out) == 0 && out && *out) {
                char *nl = strchr(out, '\n');
                if (nl) {
                    *nl = '\0';
                }
                latest_conv_id = jget(&a, out, "$.id");
                latest_conv_ms = jnum(&a, out, "$.updatedMs");
            }
            free(out);
            if (latest_portal_info(pt_id, sizeof pt_id, pt_parent, sizeof pt_parent, &pt_ms) &&
                (!latest_conv_id || pt_ms > latest_conv_ms)) {
                (void)snprintf(auto_portal, sizeof auto_portal, "%s", pt_id);
                (void)snprintf(auto_portal_parent, sizeof auto_portal_parent, "%s", pt_parent);
                free(latest_conv_id);
                latest_conv_id = NULL;
                start_portal = 1;
            }
        }
        if (!start_portal) {
            ensure_header(&a);
            char *told = full && mouse_left ? cl_setting("mouseNoticeShown") : NULL;
            if (full && mouse_left && !(told && strcmp(told, "true") == 0) && cl_setting_set("mouseNoticeShown", "true") == 0) {
                notice(&a, DIM,
                       "Terminal.app: the mouse is left to the terminal, so its selection and Cmd-C work; /mouse on gives pic "
                       "the wheel and drag-to-copy. pic settings mouse on keeps it.");
            }
            free(told);
        } else if ((o->resume && !auto_portal[0]) || auto_portal_parent[0]) {
            /* Keep header above resumed lines in a.tr without rendering before Portal Mode opens. */
            a.quiet_commit = 1;
            ensure_header(&a);
        }
        if (auto_portal[0]) {
            if (auto_portal_parent[0]) {
                resume(&a, auto_portal_parent);
            } else {
                history_seed(&a);
            }
        } else if (o->resume) {
            if (strcmp(o->resume, "latest") == 0) {
                if (latest_conv_id) {
                    resume(&a, latest_conv_id);
                } else if (o->harness || o->portal) {
                    const char *args[] = {"sessions", "--json", NULL};
                    char *out = NULL;
                    if (run_sync(&a, args, &out) == 0 && out && *out) {
                        char *nl = strchr(out, '\n'), *id;
                        if (nl) {
                            *nl = '\0';
                        }
                        id = jget(&a, out, "$.id");
                        if (id) {
                            resume(&a, id);
                        }
                        free(id);
                    }
                    free(out);
                }
            } else {
                resume_word(&a, o->resume);
            }
        } else {
            history_seed(&a);
        }
        free(latest_conv_id);
    }
    a.quiet_commit = 0;
    if (o->name && *o->name) {
        if (a.conversation[0]) {
            const char *nargs[] = {"name", a.conversation, o->name, NULL};
            char *nout = NULL;
            if (run_sync(&a, nargs, &nout) == 0) {
                (void)snprintf(a.name, sizeof a.name, "%s", o->name);
            }
            free(nout);
        } else {
            (void)snprintf(a.name, sizeof a.name, "%s", o->name);
            (void)snprintf(a.pending_name, sizeof a.pending_name, "%s", o->name);
        }
    }
    if (o->pick) {
        open_picker(&a);
    }
    if (o->harness && *o->harness) {
        (void)portal_spawn_and_open(&a, o->harness, NULL, 1);
    } else if (o->portal && *o->portal) {
        (void)portal_open_start(&a, o->portal, a.conversation[0] == '\0');
    } else if (auto_portal[0]) {
        (void)portal_open_start(&a, auto_portal, a.conversation[0] == '\0');
    }
    keychk_startup(&a);
    up_start(&a);
    {
        const char *draft = getenv("PIC_RESTART_DRAFT"); /* a restart's: the editor as it was */
        if (draft && *draft) {
            tui_editor_set(a.ed, draft);
        }
        (void)unsetenv("PIC_RESTART_DRAFT");
    }
    while (!a.quit) {
        struct pollfd p[16]; /* stdin, wake, push events, request pipes, refresh, bash, sign-in, rc, follower */
        int n = 0, timeout = -1, push_idx = -1;
        int push_fd = (a.o && a.o->event_fd) ? a.o->event_fd() : -1;
        tui_key k;
        if (resized) {
            resized = 0;
            tui_term_size(STDOUT_FILENO, &a.cols, &a.rows);
            tui_image_cell_px(STDOUT_FILENO, &a.cell_w, &a.cell_h);
            sync_image_opts(&a);
            tui_render_size(a.r, a.cols, a.rows);
            tui_render_invalidate(a.r);
            if (a.pt.on || tui_transcript_has_images(a.tr)) {
                redraw_transcript(&a);
            }
        }
        sync_title(&a);
        draw(&a);
        if (a.top_rows) {
            long up = a.top_rows;
            a.top_rows = 0;
            if (tui_render_scroll(a.r, -up)) {
                draw(&a);
            }
        }
        p[n++] = (struct pollfd){STDIN_FILENO, POLLIN, 0};
        p[n++] = (struct pollfd){wake_pipe[0], POLLIN, 0};
        if (push_fd >= 0) {
            push_idx = n;
            p[n++] = (struct pollfd){push_fd, POLLIN, 0};
        }
        if (a.run.out >= 0) {
            p[n++] = (struct pollfd){a.run.out, POLLIN, 0};
        }
        if (a.run.err >= 0) {
            p[n++] = (struct pollfd){a.run.err, POLLIN, 0};
        }
        if (a.refreshing && a.refresh.out >= 0) {
            p[n++] = (struct pollfd){a.refresh.out, POLLIN, 0};
        }
        if (a.bash.running && a.bash.c.out >= 0) {
            p[n++] = (struct pollfd){a.bash.c.out, POLLIN, 0};
        }
        if (a.lg == LG_WAIT && a.lg_child.out >= 0) {
            p[n++] = (struct pollfd){a.lg_child.out, POLLIN, 0};
        }
        if (a.lg == LG_WAIT && a.lg_child.err >= 0) {
            p[n++] = (struct pollfd){a.lg_child.err, POLLIN, 0};
        }
        if (a.rc_pairing && a.rc_child.out >= 0) {
            p[n++] = (struct pollfd){a.rc_child.out, POLLIN, 0};
        }
        if (a.rc_pairing && a.rc_child.err >= 0) {
            p[n++] = (struct pollfd){a.rc_child.err, POLLIN, 0};
        }
        if (a.rc_pairing && (timeout < 0 || timeout > 200)) {
            timeout = 200; /* a cancelled pairing's deadline */
        }
        if (a.fw_on && a.fw.out >= 0) {
            p[n++] = (struct pollfd){a.fw.out, POLLIN, 0};
        }
        if ((a.fw_on || a.rcp_want || a.rc_on || a.ov == OV_REMOTE || (!a.working && a.conversation[0])) && (timeout < 0 || timeout > 500)) {
            timeout = 500; /* the follower's start and end, pic remote's, /rc's state */
        }
        if (a.wk_n && (timeout < 0 || timeout > 1000)) {
            timeout = 1000; /* the footer's countdown */
        }
        if (a.up_kick && (timeout < 0 || timeout > 1000)) {
            timeout = 1000; /* the next pic update --auto */
        }
        if (a.up_stamp[0] && !a.up_ready) {
            long w = a.up_next - now_ms() + 1; /* the next look at pic's own file */
            if (timeout < 0 || w < timeout) {
                timeout = w < 1 ? 1 : (int)w;
            }
        }
        if ((a.refreshing || a.keychk_on || a.mc.busy) && timeout < 0) {
            timeout = 250; /* notice the refresh ending */
        }
        if (a.sp.on && (timeout < 0 || timeout > STG_POLL_MS)) {
            timeout = STG_POLL_MS; /* a setting changed elsewhere */
        }
        if (a.working || ag_has_running(&a)) {
            timeout = 80; /* the spinner */
        }
        if (a.bash.running) {
            timeout = 50; /* the command may exit without closing its pipe (a background child) */
        }
        if (a.lg == LG_WAIT && (timeout < 0 || timeout > 200)) {
            timeout = 200; /* a cancelled sign-in's deadline */
        }
        if (tui_keys_waiting(a.keys)) {
            timeout = 50; /* a lone Esc, or the start of a sequence */
        }
        if (a.probe_until) { /* close the reply window on time */
            long w = a.probe_until - now_ms() + 1;
            if (timeout < 0 || w < timeout) {
                timeout = w < 1 ? 1 : (int)w;
            }
        }
        if (tui_keys_queued(a.keys)) {
            timeout = 0; /* keys typed while the probe was answered */
        }
        {
            long wake = tui_render_wake(a.r); /* the scrollbar hiding again */
            if (a.flash[0] && a.flash_until - now_ms() > 0 && (wake < 0 || a.flash_until - now_ms() < wake)) {
                wake = a.flash_until - now_ms() + 1;
            }
            if (wake >= 0 && (timeout < 0 || wake < timeout)) {
                timeout = (int)wake;
            }
        }
        if (poll(p, (nfds_t)n, timeout) < 0 && errno != EINTR) {
            rc = 1;
            break;
        }
        stop_check();
        a.spin++;
        if (p[1].revents) {
            char buf[64];
            while (read(wake_pipe[0], buf, sizeof buf) > 0) {
            }
        }
        if (push_idx >= 0 && (p[push_idx].revents & POLLIN)) {
            ag_drain_push(&a);
        }
        if (p[0].revents & POLLIN) {
            char buf[4096];
            ssize_t got = read(STDIN_FILENO, buf, sizeof buf);
            if (got == 0) {
                break; /* the terminal went away */
            }
            if (got > 0) {
                tui_keys_feed(a.keys, buf, (size_t)got);
            }
        } else if (tui_keys_waiting(a.keys)) {
            tui_keys_flush(a.keys);
        }
        while (tui_keys_next(a.keys, &k)) {
            if (a.prog_done_shown && k.kind != TUI_KEY_MOUSE && !a.working &&
                !(a.pt.on && strcmp(a.pt.state, "running") == 0)) {
                term_status_set(&a, "idle", NULL, NULL);
            }
            if (a.mouse_released && k.kind != TUI_KEY_MOUSE && !(a.km && tui_keymap_has(a.km, "app.mouse.toggle", &k))) {
                mouse_take_back(&a); /* and the key does what it does */
            }
            /* The settings panel is above everything: it takes every key while open, and its key opens it
             * over anything, a running reply, a picker or the search box included. */
            if (a.sp.on) {
                stg_key(&a, &k);
                free(k.paste);
                continue;
            }
            if (a.au.on) {
                au_key(&a, &k);
                free(k.paste);
                continue;
            }
            if (a.mc.on) {
                mc_key(&a, &k);
                free(k.paste);
                continue;
            }
            if (a.ag.on) {
                ag_key(&a, &k);
                free(k.paste);
                continue;
            }
            if (a.km && tui_keymap_has(a.km, "app.settings.open", &k)) {
                a.esc_at = 0;
                stg_open(&a, NULL);
                free(k.paste);
                continue;
            }
            /* The model picker is the layer under it: every key is its own while it is open. */
            if (a.mp_open) {
                picker_key(&a, &k);
                free(k.paste);
                continue;
            }
            if (tui_render_search_active(a.r) && search_key(&a, &k)) {
                free(k.paste);
                continue;
            }
            /* In fullscreen the search key wins over an editor key it shares (ctrl+f, cursor right elsewhere). */
            if (a.km && tui_render_is_fullscreen(a.r) && !a.mp_open && !a.ov && !a.picking && !a.hs.on &&
                tui_keymap_has(a.km, "tui.altScreen.search", &k)) {
                (void)tui_render_search_toggle(a.r);
                free(k.paste);
                continue;
            }
            if (a.pt.on && !a.lg && !a.ep && !a.ov && !a.picking && !a.hs.on &&
                k.mods == TUI_MOD_CTRL && strcmp(k.base, "b") == 0) {
                portal_close(&a);
                free(k.paste);
                continue;
            }
            if (k.mods == TUI_MOD_SUPER && strcmp(k.base, "v") == 0 && !a.lg && !a.ep && !a.ov && !a.picking &&
                !a.hs.on) {
                clipboard_paste(&a);
                free(k.paste);
                continue;
            }
            if (!a.km || tui_keymap_apply(a.km, &k)) { /* Pi's keybindings: a key bound to nothing is dropped */
                on_key(&a, &k);
            }
            free(k.paste);
        }
        replies_apply(&a);
        if (a.working && a.run.pid > 0) {
            app_pump(&a);
        }
        if (a.bash.running) {
            bash_pump(&a);
            run_queued(&a);
            if (!a.bash.running && !a.working && !(a.pt.on && strcmp(a.pt.state, "running") == 0) && !a.prog_done_shown) {
                term_status_restore(&a);
            }
        }
        if (a.refreshing) {
            pump_refresh(&a);
        }
        if (a.keychk_on) {
            pump_keychk(&a);
        }
        if (a.lg == LG_WAIT) {
            login_pump(&a);
        }
        if (a.rc_pairing) {
            rc_pump(&a);
        }
        rcp_tick(&a);
        fw_tick(&a);
        wk_tick(&a);
        ask_tick(&a);
        kp_tick(&a);
        stg_tick(&a);
        au_tick(&a);
        up_tick(&a);
        up_pump(&a);
        mc_tick(&a);
    }
    if (a.lg == LG_WAIT) { /* quitting under a sign-in: it closes its listener and ends */
        (void)kill(a.lg_child.pid, SIGTERM);
        (void)waitpid(a.lg_child.pid, NULL, 0);
    }
    if (a.rc_pairing) { /* quitting under a pairing: the phone hears no */
        (void)kill(a.rc_child.pid, SIGTERM);
        (void)waitpid(a.rc_child.pid, NULL, 0);
    }
    fw_stop(&a); /* pic remote, if started here, keeps running */
    login_end(&a);
    if (a.bash.running) { /* quitting under a "!" command: it does not outlive pic */
        long t0 = now_ms();
        int level = 0;
        (void)kill(a.bash.c.pid, SIGINT); /* pic bash cancels the command and journals it */
        while (waitpid(a.bash.c.pid, NULL, WNOHANG) == 0) {
            (void)poll(NULL, 0, 20);
            if (now_ms() - t0 > 3000 * (level + 1) && level < 2) {
                (void)kill(a.bash.c.pid, ++level == 1 ? SIGTERM : SIGKILL);
            }
        }
    }
    if (a.working && a.run.pid > 0) { /* quitting mid-reply: tell it to stop, wait a moment, then leave it to finish */
        long t0 = now_ms();
        int status = 0, ended = 0;
        long grace = STOP_GRACE_MS;
        (void)kill(a.run.pid, SIGINT);
        while (!(ended = waitpid(a.run.pid, &status, WNOHANG) == a.run.pid) && now_ms() - t0 < QUIT_WAIT_MS) {
            struct pollfd p[2] = {{a.run.out, POLLIN, 0}, {a.run.err, POLLIN, 0}};
            (void)poll(p, 2, 100);
            (void)drain(&a.run);
        }
        /* Past the cap the request keeps going without us: it journals its own cancel (a slow disk can take
         * a long time to sync it) and ignores a reader that went away; the next open recovers if it dies. */
        if (ended) {
            run_ended(&a.run, status);
        } else {
            left_pid = a.run.pid;
#ifdef PIC_FAULTS
            if (getenv("PIC_TEST_QUIT_GRACE_MS")) {
                grace = atol(getenv("PIC_TEST_QUIT_GRACE_MS"));
            }
#endif
            quit_reaper(left_pid, a.run.out, a.run.err, grace);
        }
        child_pid = 0;
        free(a.run.outbuf.buf);
        free(a.run.errbuf.buf);
        if (a.run.in >= 0) {
            close(a.run.in);
        }
        if (a.run.out >= 0) {
            close(a.run.out);
        }
        if (a.run.err >= 0) {
            close(a.run.err);
        }
    }
    if (a.refreshing && a.refresh.pid > 0) { /* the catalog refresh: not worth waiting long for */
        long t0 = now_ms();
        (void)kill(a.refresh.pid, SIGTERM);
        while (waitpid(a.refresh.pid, NULL, WNOHANG) == 0) {
            if (now_ms() - t0 > 2000) {
                (void)kill(a.refresh.pid, SIGKILL);
                (void)waitpid(a.refresh.pid, NULL, 0);
                break;
            }
            (void)poll(NULL, 0, 20);
        }
        free(a.refresh.outbuf.buf);
        free(a.refresh.errbuf.buf);
    }
    if (a.mc.busy && a.mc.c.pid > 0) { /* /mcp's listing: not worth waiting for */
        (void)kill(a.mc.c.pid, SIGTERM);
        (void)waitpid(a.mc.c.pid, NULL, 0);
        free(a.mc.c.outbuf.buf);
        free(a.mc.c.errbuf.buf);
    }
    if (a.keychk_on && a.keychk.pid > 0) { /* a free check: not worth waiting for */
        (void)kill(a.keychk.pid, SIGTERM);
        (void)waitpid(a.keychk.pid, NULL, 0);
        free(a.keychk.outbuf.buf);
        free(a.keychk.errbuf.buf);
    }
    if (a.r && left_pid > 0 && quit_exec.envp) { /* the request still holds the conversation: end it once that lets go */
        tui_term_restore();
        pic_host_exec_start(&quit_exec, left_pid);
    } else if (a.r) {
        hook_end(&a, "prompt_input_exit");
    }
    (void)tui_render_finish(a.r);
done:
    tui_term_restore();
    if (a.pt.on && a.pt.id[0]) {
        (void)snprintf(restart_portal, sizeof restart_portal, "%s", a.pt.id);
    }
    if (a.conversation[0] && rc == 0 && !a.restart) { /* first, and flushed: what follows may be slow on a busy machine */
        printf("pic: conversation %s (pic chat --session %s, or pic tui -c)\n", a.conversation, a.conversation);
        (void)fflush(stdout);
    } else if (restart_portal[0] && rc == 0 && !a.restart) {
        printf("pic: portal %s (pic --portal %s, or pic -c)\n", restart_portal, restart_portal);
        (void)fflush(stdout);
    }
    pick_close(&a);
    ov_free(&a);
    tui_settings_free(&a.sp.l);
    tui_settings_free(&a.ag.l);
    portal_free(&a);
    app_models_free(&a);
    free(a.last_reply);
    bash_settle(&a);
    qfree(a.steer_q, &a.nsteer);
    qfree(a.follow_q, &a.nfollow);
    qfree(a.sent_q, &a.nsent);
    commands_free(&a.tpl);
    commands_free(&a.skl);
    for (int i = 0; i < a.nqueue; i++) {
        free(a.queue[i]);
    }
    free(a.stream.buf);
    free(a.thinking.buf);
    for (int i = 0; i < a.nblocks; i++) {
        block_free(&a.blocks[i]);
    }
    free(a.blocks);
    if (a.keys) {
        tui_keys_free(a.keys);
    }
    tui_keymap_free(a.km);
    tui_themeset_free(&a.themes);
    free(a.startup_warn);
    if (a.ed) {
        if (a.key_held) {
            pic_cred_wipe(a.key_held, strlen(a.key_held));
            free(a.key_held);
        }
        tui_editor_free(a.ed);
    }
    if (a.r) {
        tui_render_free(a.r);
    }
    tui_transcript_free(a.tr);
    tui_image_cache_clear();
    sqlite3_finalize(a.get);
    sqlite3_close(a.db);
    if (a.restart) {
        if (o->shutdown_subagents) {
            o->shutdown_subagents();
        }
        up_exec(&a, restart_portal);
        fputs("pic: could not start the newer pic; the conversation is saved: pic tui -c\n", stderr);
        rc = 1;
    }
    return rc;
}
