#!/usr/bin/env python3
"""Patch kernel source for two local privilege escalation CVEs.

CVE-2026-98260: fs/exec.c - POSIX CPU timers must be cleaned up right after
de_thread() so a failed exec() cannot leave a freed timer node queued on a
live task (upstream acb03d388181, 6.12.112 backport d9ae467e617c).

CVE-2026-43284: net/ipv4/esp4.c, net/ipv6/esp6.c, net/ipv4/ip_output.c,
net/ipv6/ip6_output.c - mark UDP skb frags spliced from a pipe as shared and
keep ESP input from decrypting shared frags in place (upstream f4c50a4034e6).

Usage: priv_esc_patch.py --root <kernel_platform/common>
Idempotent: files that already carry the fix are left untouched.
"""

import argparse
import os
import sys


def read_text(path):
    with open(path, "r", encoding="utf-8", errors="strict") as f:
        return f.read()


def write_text(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def replace_once(text, old, new, tag):
    n = text.count(old)
    if n != 1:
        raise SystemExit("[!] %s: expected 1 match, found %d" % (tag, n))
    return text.replace(old, new, 1)


EXEC_PATCHES = [
    (
        "posixtimer_exec helper",
        "EXPORT_SYMBOL_GPL(__set_task_comm);\n",
        "EXPORT_SYMBOL_GPL(__set_task_comm);\n"
        "\n"
        "static void posixtimer_exec(struct task_struct *me)\n"
        "{\n"
        "#ifdef CONFIG_POSIX_TIMERS\n"
        "\tspin_lock_irq(&me->sighand->siglock);\n"
        "\tposix_cpu_timers_exit(me);\n"
        "\tspin_unlock_irq(&me->sighand->siglock);\n"
        "\texit_itimers(me);\n"
        "\tflush_itimer_signals();\n"
        "#endif\n"
        "}\n",
    ),
    (
        "de_thread cleanup call",
        "\tretval = de_thread(me);\n"
        "\tif (retval)\n"
        "\t\tgoto out;\n"
        "\t/* see the comment in check_unsafe_exec() */\n",
        "\tretval = de_thread(me);\n"
        "\tif (retval)\n"
        "\t\tgoto out;\n"
        "\n"
        "\t/*\n"
        "\t * This must be done here to ensure that POSIX CPU timers which were\n"
        "\t * armed on the current task are dequeued from me::posix_cputimers.\n"
        "\t * Otherwise in case of a TID switch the deletion of the related POSIX\n"
        "\t * timer would not remove an enqueued timer because the TID lookup\n"
        "\t * of the old TID fails.\n"
        "\t */\n"
        "\tposixtimer_exec(me);\n"
        "\n"
        "\t/* see the comment in check_unsafe_exec() */\n",
    ),
    (
        "drop late timer cleanup",
        "\tretval = exec_task_namespaces();\n"
        "\tif (retval)\n"
        "\t\tgoto out_unlock;\n"
        "\n"
        "#ifdef CONFIG_POSIX_TIMERS\n"
        "\tspin_lock_irq(&me->sighand->siglock);\n"
        "\tposix_cpu_timers_exit(me);\n"
        "\tspin_unlock_irq(&me->sighand->siglock);\n"
        "\texit_itimers(me);\n"
        "\tflush_itimer_signals();\n"
        "#endif\n"
        "\n"
        "\t/*\n"
        "\t * Make the signal table private.\n",
        "\tretval = exec_task_namespaces();\n"
        "\tif (retval)\n"
        "\t\tgoto out_unlock;\n"
        "\n"
        "\t/*\n"
        "\t * Make the signal table private.\n",
    ),
]

ESP_INPUT_OLD = (
    "\t\t} else if (!skb_has_frag_list(skb)) {\n"
    "\t\t\tnfrags = skb_shinfo(skb)->nr_frags;\n"
)
ESP_INPUT_NEW = (
    "\t\t} else if (!skb_has_frag_list(skb) &&\n"
    "\t\t\t   !skb_has_shared_frag(skb)) {\n"
    "\t\t\tnfrags = skb_shinfo(skb)->nr_frags;\n"
)

UDP_SPLICE_OLD = (
    "\t\t\terr = skb_splice_from_iter(skb, &msg->msg_iter, copy,\n"
    "\t\t\t\t\t\t   sk->sk_allocation);\n"
    "\t\t\tif (err < 0)\n"
    "\t\t\t\tgoto error;\n"
    "\t\t\tcopy = err;\n"
    "\t\t\twmem_alloc_delta += copy;\n"
)
UDP_SPLICE_NEW = (
    "\t\t\terr = skb_splice_from_iter(skb, &msg->msg_iter, copy,\n"
    "\t\t\t\t\t\t   sk->sk_allocation);\n"
    "\t\t\tif (err < 0)\n"
    "\t\t\t\tgoto error;\n"
    "\t\t\tcopy = err;\n"
    "\t\t\tif (!(flags & MSG_NO_SHARED_FRAGS))\n"
    "\t\t\t\tskb_shinfo(skb)->flags |= SKBFL_SHARED_FRAG;\n"
    "\t\t\twmem_alloc_delta += copy;\n"
)


def patch_file(path, marker, edits):
    if not os.path.isfile(path):
        raise SystemExit("[!] missing source file: " + path)
    text = read_text(path)
    if marker in text:
        print("[=] already patched: " + path)
        return False
    for tag, old, new in edits:
        text = replace_once(text, old, new, os.path.basename(path) + " " + tag)
    write_text(path, text)
    print("[+] patched: " + path)
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=".", help="kernel_platform/common checkout")
    args = ap.parse_args()
    root = os.path.abspath(args.root)

    changed = 0
    changed += patch_file(
        os.path.join(root, "fs", "exec.c"), "posixtimer_exec", EXEC_PATCHES
    )
    for rel in ("net/ipv4/esp4.c", "net/ipv6/esp6.c"):
        changed += patch_file(
            os.path.join(root, rel),
            "skb_has_shared_frag",
            [("esp input shared frag", ESP_INPUT_OLD, ESP_INPUT_NEW)],
        )
    for rel in ("net/ipv4/ip_output.c", "net/ipv6/ip6_output.c"):
        changed += patch_file(
            os.path.join(root, rel),
            "SKBFL_SHARED_FRAG",
            [("udp splice shared frag", UDP_SPLICE_OLD, UDP_SPLICE_NEW)],
        )

    if changed:
        print("[*] files changed: %d" % changed)
    else:
        print("[*] nothing to do (all patches already applied)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
