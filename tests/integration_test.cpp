// integration_test.cpp - whole-system behaviors: a TCP HTTP server + client
// over the (loopback) net stack, pipelines, and file redirection.
#include "test.h"

// ---------------------------------------------------------------------------
// httpd (background) serves /www; wget fetches it over a loopback TCP conn
// ---------------------------------------------------------------------------
TEST(httpd_wget_loopback) {
    Booted b({ "httpd 8080 &", "sleep 100",
               "wget http://127.0.0.1:8080/", "exit" }, "ram", 30000);
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "httpd: listening on 0.0.0.0:8080");
    // the page body, served by the in-kernel httpd program
    T_HAS(b.out(), "hello from /www");
    T_LACKS(b.out(), "wget: connect failed");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}

// ---------------------------------------------------------------------------
// a 404 for a missing path
// ---------------------------------------------------------------------------
TEST(httpd_404_for_missing_path) {
    Booted b({ "httpd 8080 &", "sleep 100",
               "wget http://127.0.0.1:8080/nope.html", "exit" }, "ram", 30000);
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "not found");
    T_OK(!b.k->task(1));
}

// ---------------------------------------------------------------------------
// pipeline: two forked children wired by a pipe
// ---------------------------------------------------------------------------
TEST(pipeline_echo_cat) {
    Booted b({ "echo abc123 | cat", "exit" });
    T_OK(boot_and_run(b));
    T_HAS(b.out(), "abc123");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}

// ---------------------------------------------------------------------------
// output redirection to a file, then read it back
// ---------------------------------------------------------------------------
TEST(redirection_write_then_read) {
    Booted b({ "echo secret-data > /tmp/out",
               "cat /tmp/out",
               "exit" });
    T_OK(boot_and_run(b));
    // the redirected program's stdout went to the file; cat prints it back
    T_HAS(b.out(), "secret-data");
    T_OK(!b.k->task(1));
    T_EQ((s64)b.k->live_tasks(), 0);
}
