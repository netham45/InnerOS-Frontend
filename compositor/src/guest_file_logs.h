/* Guest-side read-only followers. The compositor spawns this under
 * LKL_SPAWN_F_CONSOLE; output shares the existing rate-limited guest-process
 * stream with journalctl. No guest files, services, or configuration are changed. */
#ifndef PS5WL_GUEST_FILE_LOGS_H
#define PS5WL_GUEST_FILE_LOGS_H

static const char guest_file_logs_argv[] = "/bin/sh\0-c\0"
    "( while :; do "
    "for runtime in /run/user/[0-9]*; do "
    "[ -d \"$runtime\" ] || continue; uid=${runtime##*/}; "
    "[ \"$uid\" -ge 1000 ] 2>/dev/null || continue; "
    "home=$(getent passwd \"$uid\" | cut -d: -f6); "
    "[ -d \"$home/.local/share/Steam\" ] || continue; "
    "steam=$home/.local/share/Steam; "
    "for file in \"$steam\"/logs/console_log.txt \"$steam\"/logs/content_log.txt \"$steam\"/logs/bootstrap_log.txt; do "
    "[ -f \"$file\" ] && printf '%s\\n' \"$file\"; done; "
    "now=$(date +%s); "
    "for file in \"$home\"/steam-*.log "
    "\"$steam\"/steamapps/compatdata/*/pfx/drive_c/users/steamuser/AppData/Local/*/Saved/Logs/*.log; do "
    "[ -f \"$file\" ] || continue; modified=$(stat -c %Y -- \"$file\") || continue; "
    "[ \"$modified\" -ge \"$((now - 600))\" ] && printf '%s\\n' \"$file\"; done; "
    "for dir in \"$steam\"/steamapps/compatdata/*/pfx/drive_c/users/steamuser/AppData/Local/*/Saved/Crashes; do "
    "[ -d \"$dir\" ] && find \"$dir\" -type f -mmin -10 -print; done; "
    "done; sleep 5; done ) 2>/dev/null | "
    "while IFS= read -r file; do "
    "case \"$seen\" in *\"\n$file\n\"*) continue;; esac; "
    "case \"$file\" in */Saved/Crashes/*) "
    "case \"$file\" in *.txt|*.log|*.xml|*.json|*.ini|*.runtime-xml) ;; "
    "*) [ \"${artifacts:-0}\" -lt 8 ] || continue; "
    "artifacts=$((artifacts + 1)); seen=\"$seen\n$file\n\"; "
    "printf 'guest-file crash artifact: %.320s\\n' \"$file\"; continue;; esac;; esac; "
    "[ \"${count:-0}\" -lt 24 ] || continue; "
    "count=$((count + 1)); seen=\"$seen\n$file\n\"; "
    "( tail -n 32 -F -- \"$file\" 2>/dev/null | "
    "awk -W interactive -v label=\"$file\" '"
    "{ now=systime(); if (now != second) { second=now; normal=0; errors=0; fatal=0; boot=0 } "
    "text=tolower($0); "
    "if (label ~ /bootstrap_log/ && text ~ /startup -|checking for update|verif|download|install|unpack|shutdown/) "
    "{ if (boot++ >= 12) next } "
    "else if (text ~ /fatal|crash|exception|device.lost|failed to initialize/) "
    "{ if (fatal++ >= 2) next } "
    "else if (text ~ /error|err:|failed|warn/) { if (errors++ >= 1) next } "
    "else if (normal++ >= 1) next; "
    "printf \"guest-file %s: %.320s\\n\", substr(label, length(label) > 150 ? length(label) - 149 : 1), $0; fflush() }' "
    ") & "
    "done\0";

#endif
