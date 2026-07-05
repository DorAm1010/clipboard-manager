/*
 * paste_target.c — a minimal GTK text entry for manually verifying
 * auto-paste in the Dockerfile.linux-gui test desktop.
 *
 * xterm/bash doesn't bind Ctrl+V to "paste" (readline treats it as
 * quoted-insert instead), so it can't show a synthesized paste landing as
 * visible text. A plain GtkEntry does bind Ctrl+V to paste like any normal
 * GUI text field, so clicking into this window before selecting an entry
 * in the clipboard-manager popup lets you see the pasted text appear
 * directly, and the window title doubles as on-screen usage instructions.
 */

#include <gtk/gtk.h>

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);

    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    // Plain ASCII deliberately: a non-ASCII character here (the title
    // originally used an em-dash) breaks the legacy WM_NAME X property GTK
    // also sets alongside the modern UTF-8 _NET_WM_NAME one, causing it to
    // fall back to the program's name instead — visible as some window
    // tools (e.g. xdotool getwindowname) showing "paste-target" instead of
    // the real title.
    gtk_window_set_title(GTK_WINDOW(window), "Paste Test - click here, then select an entry in the popup");
    gtk_window_set_default_size(GTK_WINDOW(window), 500, 60);
    // Positioned below the xterm window (started at +40+40, roughly
    // 700x420 at typical font metrics) so the two don't overlap.
    gtk_window_move(GTK_WINDOW(window), 40, 480);

    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "pasted text will appear here");
    gtk_container_add(GTK_CONTAINER(window), entry);

    gtk_widget_show_all(window);
    gtk_main();
    return 0;
}
