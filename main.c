#include <gtk/gtk.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- Configuration loaded from .env ---------- */
typedef struct {
    char host[256];
    char user[128];
    char pass[256];
    char remote_path[512];
    gboolean loaded;
} Config;

static Config g_config;

/* ---------- Widgets we need to update from callbacks ---------- */
typedef struct {
    GtkWidget *window;
    GtkWidget *log_view;
    GtkTextBuffer *log_buffer;
    GtkWidget *status_label;
    GtkWidget *commit_label;
    GtkWidget *target_label;

    GtkWidget *btn_test;
    GtkWidget *btn_pull;
    GtkWidget *btn_pip;
    GtkWidget *btn_migrate;
    GtkWidget *btn_static;
    GtkWidget *btn_restart;
    GtkWidget *btn_full_deploy;
    GtkWidget *btn_check_commit;
    GtkWidget *btn_clear_log;
} AppWidgets;

static AppWidgets g_widgets;
static gboolean g_running = FALSE;

/* ---------- Small string helpers ---------- */
static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

/* ---------- .env loader ---------- */
static gboolean load_config(const char *path, Config *cfg) {
    FILE *f = fopen(path, "r");
    if (!f) return FALSE;

    char line[1024];
    memset(cfg, 0, sizeof(Config));

    while (fgets(line, sizeof(line), f)) {
        trim_newline(line);
        if (line[0] == '\0' || line[0] == '#') continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;

        if (strcmp(key, "SERVER_HOST") == 0) snprintf(cfg->host, sizeof(cfg->host), "%s", val);
        else if (strcmp(key, "SERVER_USER") == 0) snprintf(cfg->user, sizeof(cfg->user), "%s", val);
        else if (strcmp(key, "SERVER_PASS") == 0) snprintf(cfg->pass, sizeof(cfg->pass), "%s", val);
        else if (strcmp(key, "SERVER_PATH") == 0) snprintf(cfg->remote_path, sizeof(cfg->remote_path), "%s", val);
    }
    fclose(f);

    cfg->loaded = (cfg->host[0] && cfg->user[0] && cfg->pass[0] && cfg->remote_path[0]);
    return cfg->loaded;
}

/* ---------- Thread-safe log appending ---------- */
/* Data passed into g_idle_add must be heap-allocated and freed by the
 * idle callback itself - the worker thread cannot touch GTK directly. */
typedef struct {
    char *text;
} LogMsg;

static gboolean append_log_idle(gpointer data) {
    LogMsg *msg = (LogMsg *)data;
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(g_widgets.log_buffer, &end);
    gtk_text_buffer_insert(g_widgets.log_buffer, &end, msg->text, -1);

    GtkTextMark *mark = gtk_text_buffer_get_insert(g_widgets.log_buffer);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(g_widgets.log_view), mark);

    g_free(msg->text);
    g_free(msg);
    return G_SOURCE_REMOVE;
}

static void log_append(const char *fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    LogMsg *msg = g_new(LogMsg, 1);
    msg->text = g_strdup(buf);
    g_idle_add(append_log_idle, msg);
}

/* ---------- Status label updates (thread-safe via idle) ----------
 * Colors are applied via a CSS class + a global CSS provider (set up in
 * activate()), NOT via Pango markup. GTK3 themes can silently override
 * <span foreground="..."> markup on labels; a CSS provider targeting a
 * named widget cannot be overridden the same way, so this is the reliable
 * approach across different system themes. */
typedef struct {
    char *text;
    char *style_class;
} StatusMsg;

static gboolean set_status_idle(gpointer data) {
    StatusMsg *msg = (StatusMsg *)data;

    gtk_label_set_text(GTK_LABEL(g_widgets.status_label), msg->text);

    GtkStyleContext *ctx = gtk_widget_get_style_context(g_widgets.status_label);
    gtk_style_context_remove_class(ctx, "working");
    gtk_style_context_remove_class(ctx, "success");
    gtk_style_context_remove_class(ctx, "error");
    gtk_style_context_add_class(ctx, msg->style_class);

    g_free(msg->text);
    g_free(msg->style_class);
    g_free(msg);
    return G_SOURCE_REMOVE;
}

/* style_class must be one of: "working", "success", "error" */
static void set_status(const char *text, const char *style_class) {
    StatusMsg *msg = g_new(StatusMsg, 1);
    msg->text = g_strdup(text);
    msg->style_class = g_strdup(style_class);
    g_idle_add(set_status_idle, msg);
}

static gboolean set_commit_label_idle(gpointer data) {
    char *text = (char *)data;
    gtk_label_set_text(GTK_LABEL(g_widgets.commit_label), text);
    g_free(text);
    return G_SOURCE_REMOVE;
}

static void set_commit_label(const char *text) {
    g_idle_add(set_commit_label_idle, g_strdup(text));
}

/* ---------- Enable/disable all action buttons (thread-safe via idle) ---------- */
static gboolean set_buttons_enabled_idle(gpointer data) {
    gboolean enabled = GPOINTER_TO_INT(data);
    gtk_widget_set_sensitive(g_widgets.btn_test, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_pull, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_pip, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_migrate, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_static, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_restart, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_full_deploy, enabled);
    gtk_widget_set_sensitive(g_widgets.btn_check_commit, enabled);
    return G_SOURCE_REMOVE;
}

static void set_buttons_enabled(gboolean enabled) {
    g_idle_add(set_buttons_enabled_idle, GINT_TO_POINTER(enabled));
}

/* ---------- Run one remote command via sshpass, streaming output into the log ----------
 * Returns TRUE on success (exit code 0), FALSE otherwise.
 * If capture_output is non-NULL, the full stdout is also copied into it
 * (caller must g_free it) - used for the commit-check command, where we want
 * to parse the result, not just display it.
 *
 * Note on quoting: the whole remote_cmd is wrapped in single quotes below,
 * so remote_cmd itself must use DOUBLE quotes internally if it needs any
 * quoting (see step_check_commit) - nesting single quotes inside single
 * quotes breaks the local shell's parsing before ssh ever runs. */
static gboolean run_remote_command(const char *label, const char *remote_cmd, char **capture_output) {
    log_append("\n=== %s ===\n", label);

    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
        "sshpass -p '%s' ssh -o StrictHostKeyChecking=accept-new -o ConnectTimeout=15 "
        "%s@%s 'cd %s && %s' 2>&1",
        g_config.pass, g_config.user, g_config.host, g_config.remote_path, remote_cmd);

    FILE *pipe = popen(cmd, "r");
    if (!pipe) {
        log_append("[ERROR] Could not start command (popen failed).\n");
        return FALSE;
    }

    GString *collected = capture_output ? g_string_new(NULL) : NULL;
    char buffer[1024];
    while (fgets(buffer, sizeof(buffer), pipe) != NULL) {
        log_append("%s", buffer);
        if (collected) g_string_append(collected, buffer);
    }

    int status = pclose(pipe);
    gboolean ok = (status == 0);

    if (ok) {
        log_append("[OK] %s succeeded.\n", label);
    } else {
        log_append("[ERROR] %s failed (exit code: %d).\n", label, WEXITSTATUS(status));
        log_append("See the output above for details. This may be a connection or permissions issue.\n");
    }

    if (capture_output) {
        *capture_output = g_string_free(collected, FALSE);
    }
    return ok;
}

/* ---------- Individual deploy steps (run on worker thread) ---------- */
static gboolean step_test_connection(void) {
    return run_remote_command("Connection Test", "echo 'Connection successful' && pwd", NULL);
}

static gboolean step_git_pull(void) {
    /* Deliberately a hard reset to origin/main, not a plain pull. This
     * permanently avoids "cannot pull with rebase: unstaged changes"
     * because the server is never expected to have local changes worth
     * keeping. Don't run this if you've hand-edited files on the server. */
    return run_remote_command("Git Pull (hard reset to origin/main)",
        "git fetch origin main && git reset --hard origin/main", NULL);
}

static gboolean step_pip_install(void) {
    /* Calls the venv's pip binary directly by path instead of
     * "source venv/bin/activate && pip install ...". This avoids shell
     * incompatibility: activate scripts are bash-specific and break if the
     * remote account's login shell is csh/tcsh (which don't understand
     * bash's case/esac syntax). Calling the binary directly works
     * regardless of the remote default shell. */
    return run_remote_command("Pip Install", "venv/bin/pip install -r requirements.txt", NULL);
}

static gboolean step_migrate(void) {
    return run_remote_command("Migrations", "venv/bin/python manage.py migrate", NULL);
}

static gboolean step_collectstatic(void) {
    return run_remote_command("Collect Static", "venv/bin/python manage.py collectstatic --noinput", NULL);
}

static gboolean step_restart_service(void) {
    /* Requires passwordless sudo for exactly this command on the server:
     *   sudo visudo
     *   toscanono ALL=(ALL) NOPASSWD: /bin/systemctl restart ebbweb
     * Without this, a GUI app with no TTY cannot supply a sudo password and
     * this step will fail cleanly with a clear log message instead of
     * hanging forever. */
    return run_remote_command("Restart Service", "sudo systemctl restart ebbweb", NULL);
}

static gboolean step_check_commit(void) {
    char *output = NULL;
    gboolean ok = run_remote_command("Check Server Commit",
        "git log -1 --pretty=format:\"%h|%s|%cd\" --date=format:\"%d %b %Y %H:%M\"", &output);

    if (ok && output) {
        char *line = output;
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';

        char *hash = strtok(line, "|");
        char *subject = strtok(NULL, "|");
        char *date = strtok(NULL, "|");

        char display[512];
        if (hash && subject && date) {
            snprintf(display, sizeof(display), "Server HEAD: %s - %s (%s)", hash, subject, date);
        } else {
            snprintf(display, sizeof(display), "Server HEAD: (could not parse output)");
        }
        set_commit_label(display);
    } else {
        set_commit_label("Server HEAD: check failed");
    }

    g_free(output);
    return ok;
}

/* ---------- Worker thread launchers ---------- */
typedef gboolean (*StepFn)(void);

static gpointer generic_step_thread(gpointer data) {
    StepFn fn = (StepFn)data;
    set_status("Running...", "working");
    gboolean ok = fn();
    if (ok) set_status("Last operation succeeded.", "success");
    else set_status("Last operation failed - check the log.", "error");
    set_buttons_enabled(TRUE);
    g_running = FALSE;
    return NULL;
}

static void launch_step(StepFn fn) {
    if (g_running || !g_config.loaded) return;
    g_running = TRUE;
    set_buttons_enabled(FALSE);
    g_thread_new("step-thread", generic_step_thread, (gpointer)fn);
}

static gpointer full_deploy_thread(gpointer data) {
    (void)data;
    set_status("Full deploy running...", "working");
    log_append("\n########## FULL DEPLOY STARTED ##########\n");

    gboolean ok = step_git_pull()
               && step_pip_install()
               && step_migrate()
               && step_collectstatic()
               && step_restart_service();

    if (ok) {
        log_append("\n########## FULL DEPLOY SUCCEEDED ##########\n");
        set_status("Full deploy succeeded.", "success");
        step_check_commit();
    } else {
        log_append("\n########## DEPLOY STOPPED (a step failed) ##########\n");
        set_status("Deploy failed - check the log.", "error");
    }

    set_buttons_enabled(TRUE);
    g_running = FALSE;
    return NULL;
}

static void launch_full_deploy(void) {
    if (g_running || !g_config.loaded) return;
    g_running = TRUE;
    set_buttons_enabled(FALSE);
    g_thread_new("full-deploy-thread", full_deploy_thread, NULL);
}

/* ---------- GTK signal handlers ---------- */
static void on_test_clicked(GtkButton *b, gpointer d)      { (void)b; (void)d; launch_step(step_test_connection); }
static void on_pull_clicked(GtkButton *b, gpointer d)      { (void)b; (void)d; launch_step(step_git_pull); }
static void on_pip_clicked(GtkButton *b, gpointer d)       { (void)b; (void)d; launch_step(step_pip_install); }
static void on_migrate_clicked(GtkButton *b, gpointer d)   { (void)b; (void)d; launch_step(step_migrate); }
static void on_static_clicked(GtkButton *b, gpointer d)    { (void)b; (void)d; launch_step(step_collectstatic); }
static void on_restart_clicked(GtkButton *b, gpointer d)   { (void)b; (void)d; launch_step(step_restart_service); }
static void on_commit_clicked(GtkButton *b, gpointer d)    { (void)b; (void)d; launch_step(step_check_commit); }
static void on_full_deploy_clicked(GtkButton *b, gpointer d) { (void)b; (void)d; launch_full_deploy(); }

static void on_clear_log_clicked(GtkButton *b, gpointer d) {
    (void)b; (void)d;
    gtk_text_buffer_set_text(g_widgets.log_buffer, "", -1);
}

/* ---------- Build the UI ---------- */
static GtkWidget *make_button(const char *label) {
    GtkWidget *btn = gtk_button_new_with_label(label);
    gtk_widget_set_size_request(btn, 170, 40);
    return btn;
}

static void activate(GtkApplication *app, gpointer user_data) {
    (void)user_data;

    g_widgets.window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(g_widgets.window), "EBBWRT");
    gtk_window_set_default_size(GTK_WINDOW(g_widgets.window), 900, 650);

    /* CSS provider for status label colors. Applied at the screen level so
     * it always wins over the active GTK theme's own label styling. */
    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(provider,
        "#status-label.working { color: #e6a817; }"
        "#status-label.success { color: #3fb950; }"
        "#status-label.error   { color: #f85149; }",
        -1, NULL);
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(root), 12);
    gtk_container_add(GTK_CONTAINER(g_widgets.window), root);

    /* --- Header info --- */
    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title), "<b>ebbweb | Remote Tool</b>");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(root), title, FALSE, FALSE, 0);

    g_widgets.target_label = gtk_label_new(NULL);
    gtk_widget_set_halign(g_widgets.target_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(root), g_widgets.target_label, FALSE, FALSE, 0);

    g_widgets.commit_label = gtk_label_new("Server HEAD: not checked yet");
    gtk_widget_set_halign(g_widgets.commit_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(root), g_widgets.commit_label, FALSE, FALSE, 0);

    g_widgets.status_label = gtk_label_new("Ready.");
    gtk_widget_set_name(g_widgets.status_label, "status-label");
    gtk_widget_set_halign(g_widgets.status_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(root), g_widgets.status_label, FALSE, FALSE, 4);

    GtkWidget *sep1 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(root), sep1, FALSE, FALSE, 4);

    /* --- Button grid --- */
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    gtk_box_pack_start(GTK_BOX(root), grid, FALSE, FALSE, 0);

    g_widgets.btn_test = make_button("Test Connection");
    g_widgets.btn_pull = make_button("Git Pull");
    g_widgets.btn_pip = make_button("Pip Install");
    g_widgets.btn_migrate = make_button("Migrations");
    g_widgets.btn_static = make_button("Collect Static");
    g_widgets.btn_restart = make_button("Restart Service");
    g_widgets.btn_check_commit = make_button("Check Server Commit");

    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_test,         0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_pull,         1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_pip,          2, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_migrate,      0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_static,       1, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_restart,      2, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_check_commit, 0, 2, 1, 1);

    g_widgets.btn_full_deploy = gtk_button_new_with_label("FULL DEPLOY");
    gtk_widget_set_size_request(g_widgets.btn_full_deploy, 260, 50);
    GtkStyleContext *ctx = gtk_widget_get_style_context(g_widgets.btn_full_deploy);
    gtk_style_context_add_class(ctx, "suggested-action");
    gtk_grid_attach(GTK_GRID(grid), g_widgets.btn_full_deploy, 1, 2, 2, 1);

    GtkWidget *sep2 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(root), sep2, FALSE, FALSE, 8);

    /* --- Log area --- */
    GtkWidget *log_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *log_title = gtk_label_new("Log:");
    gtk_widget_set_halign(log_title, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(log_header), log_title, TRUE, TRUE, 0);
    g_widgets.btn_clear_log = gtk_button_new_with_label("Clear Log");
    gtk_box_pack_end(GTK_BOX(log_header), g_widgets.btn_clear_log, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), log_header, FALSE, FALSE, 0);

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);

    g_widgets.log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(g_widgets.log_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(g_widgets.log_view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(g_widgets.log_view), GTK_WRAP_WORD_CHAR);
    g_widgets.log_buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(g_widgets.log_view));

    gtk_container_add(GTK_CONTAINER(scroll), g_widgets.log_view);
    gtk_box_pack_start(GTK_BOX(root), scroll, TRUE, TRUE, 0);

    /* --- Signals --- */
    g_signal_connect(g_widgets.btn_test, "clicked", G_CALLBACK(on_test_clicked), NULL);
    g_signal_connect(g_widgets.btn_pull, "clicked", G_CALLBACK(on_pull_clicked), NULL);
    g_signal_connect(g_widgets.btn_pip, "clicked", G_CALLBACK(on_pip_clicked), NULL);
    g_signal_connect(g_widgets.btn_migrate, "clicked", G_CALLBACK(on_migrate_clicked), NULL);
    g_signal_connect(g_widgets.btn_static, "clicked", G_CALLBACK(on_static_clicked), NULL);
    g_signal_connect(g_widgets.btn_restart, "clicked", G_CALLBACK(on_restart_clicked), NULL);
    g_signal_connect(g_widgets.btn_check_commit, "clicked", G_CALLBACK(on_commit_clicked), NULL);
    g_signal_connect(g_widgets.btn_full_deploy, "clicked", G_CALLBACK(on_full_deploy_clicked), NULL);
    g_signal_connect(g_widgets.btn_clear_log, "clicked", G_CALLBACK(on_clear_log_clicked), NULL);

    /* --- Load config and set initial UI state --- */
    if (load_config(".env", &g_config)) {
        char target_text[768];
        snprintf(target_text, sizeof(target_text), "Target: %s@%s:%s",
            g_config.user, g_config.host, g_config.remote_path);
        gtk_label_set_text(GTK_LABEL(g_widgets.target_label), target_text);
    } else {
        gtk_label_set_text(GTK_LABEL(g_widgets.target_label),
            "WARNING: .env file not found or incomplete. SERVER_HOST, SERVER_USER, SERVER_PASS, SERVER_PATH are required.");
        set_buttons_enabled(FALSE);
    }

    gtk_widget_show_all(g_widgets.window);
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("com.bilgehanhoca.bdtools_c", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
