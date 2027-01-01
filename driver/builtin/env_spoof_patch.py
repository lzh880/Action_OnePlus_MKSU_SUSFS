# -*- coding: utf-8 -*-
"""Kernel env spoof (pure kernel): make /proc/cmdline and /proc/bootconfig report
a locked/verified boot state instead of orange/unlocked.

Run inside the kernel common/ tree (workflow inject step does `cd common`):
    python3 env_spoof_patch.py
Local test:
    python3 env_spoof_patch.py --root <dir with fs/proc/cmdline.c + fs/proc/bootconfig.c>

Patches (idempotent, non-fatal on anchor miss):
  fs/proc/cmdline.c    : cmdline_proc_show() calls __env_fix(saved_command_line)
  fs/proc/bootconfig.c : boot_config_proc_show() calls __env_fix(saved_boot_config)

__env_fix() rewrites in place:
  verifiedbootstate=orange  -> verifiedbootstate=green
  flash.locked=0            -> flash.locked=1
  device_state=unlocked     -> device_state=locked
(both plain key=value and bootconfig key = "value" forms, both androidboot./oplusboot. prefixes)
"""
import io
import os
import sys

HELPER = '''
static void __env_fix(char *s)
{
\tstatic const char *const fr[] = {
\t\t"verifiedbootstate=orange", "verifiedbootstate=\\"orange\\"",
\t\t"verifiedbootstate = \\"orange\\"",
\t\t"flash.locked=0", "flash.locked=\\"0\\"", "flash.locked = \\"0\\"",
\t\t"device_state=unlocked", "device_state=\\"unlocked\\"",
\t\t"device_state = \\"unlocked\\"",
\t};
\tstatic const char *const to[] = {
\t\t"verifiedbootstate=green", "verifiedbootstate=\\"green\\"",
\t\t"verifiedbootstate = \\"green\\"",
\t\t"flash.locked=1", "flash.locked=\\"1\\"", "flash.locked = \\"1\\"",
\t\t"device_state=locked", "device_state=\\"locked\\"",
\t\t"device_state = \\"locked\\"",
\t};
\tunsigned int i;

\tfor (i = 0; i < sizeof(fr) / sizeof(fr[0]); i++) {
\t\tchar *p;
\t\tsize_t fl = strlen(fr[i]), tl = strlen(to[i]);

\t\twhile ((p = strstr(s, fr[i])) != NULL) {
\t\t\tmemmove(p + tl, p + fl, strlen(p + fl) + 1);
\t\t\tmemcpy(p, to[i], tl);
\t\t}
\t}
}

'''


def patch_cmdline(path):
    s = io.open(path, encoding="utf-8", errors="replace", newline="").read()
    if "__env_fix" in s:
        return "already"
    old = "seq_puts(m, saved_command_line);"
    if old not in s or "static int cmdline_proc_show" not in s:
        return "anchor-miss"
    s = s.replace(old, "__env_fix(saved_command_line);\n\t" + old, 1)
    s = s.replace("static int cmdline_proc_show", HELPER + "static int cmdline_proc_show", 1)
    if "#include <linux/string.h>" not in s:
        s = s.replace("#include <linux/fs.h>", "#include <linux/fs.h>\n#include <linux/string.h>", 1)
    io.open(path, "w", encoding="utf-8", newline="").write(s)
    return "ok"


def patch_bootconfig(path):
    s = io.open(path, encoding="utf-8", errors="replace", newline="").read()
    if "__env_fix" in s:
        return "already"
    old = "if (saved_boot_config)\n\t\tseq_puts(m, saved_boot_config);"
    new = ("if (saved_boot_config) {\n\t\t__env_fix(saved_boot_config);\n"
           "\t\tseq_puts(m, saved_boot_config);\n\t}")
    if old not in s:
        # fallback: single-line form
        old2 = "if (saved_boot_config)\n\t\tseq_puts(m, saved_boot_config)"
        if old2 not in s:
            return "anchor-miss"
        old = old2
        new = ("if (saved_boot_config) {\n\t\t__env_fix(saved_boot_config);\n"
               "\t\tseq_puts(m, saved_boot_config);\n\t}")
    if "static int boot_config_proc_show" not in s:
        return "anchor-miss"
    s = s.replace(old, new, 1)
    s = s.replace("static int boot_config_proc_show", HELPER + "static int boot_config_proc_show", 1)
    if "#include <linux/string.h>" not in s:
        s = s.replace("#include <linux/fs.h>", "#include <linux/fs.h>\n#include <linux/string.h>", 1)
    io.open(path, "w", encoding="utf-8", newline="").write(s)
    return "ok"


def main():
    root = "."
    argv = sys.argv[1:]
    if "--root" in argv:
        root = argv[argv.index("--root") + 1]
    rc = 0
    for rel, fn in (("fs/proc/cmdline.c", patch_cmdline),
                    ("fs/proc/bootconfig.c", patch_bootconfig)):
        p = os.path.join(root, rel)
        if not os.path.exists(p):
            print("[env-spoof] MISSING", rel)
            rc = 1
            continue
        try:
            r = fn(p)
        except Exception as e:  # noqa
            print("[env-spoof] ERR", rel, e)
            rc = 1
            continue
        print("[env-spoof]", rel, "->", r)
        if r == "anchor-miss":
            rc = 1
    sys.exit(rc)


if __name__ == "__main__":
    main()
