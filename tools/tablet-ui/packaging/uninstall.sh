#!/bin/sh
# Uninstall ShengTabletUI (pure userspace). Never touches kernel, boot, or authdb.
set -u

if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行：sudo ./uninstall.sh"
    exit 1
fi

STATUS=0

launchctl_is_missing() {
    rc=$1
    out=$2
    if [ "$rc" -eq 113 ]; then
        return 0
    fi
    printf '%s\n' "$out" | /usr/bin/grep -qE 'Could not find service|Could not find domain'
}

/bin/echo "正在停止 ShengTabletUI ..."
pg_rc=0
/usr/bin/pgrep -x ShengTabletUI >/dev/null 2>&1 || pg_rc=$?
if [ "$pg_rc" -eq 0 ]; then
    /usr/bin/pkill -x ShengTabletUI || STATUS=1
    sleep 1
    pg_rc2=0
    /usr/bin/pgrep -x ShengTabletUI >/dev/null 2>&1 || pg_rc2=$?
    if [ "$pg_rc2" -eq 0 ]; then
        /usr/bin/pkill -9 -x ShengTabletUI || STATUS=1
    elif [ "$pg_rc2" -gt 1 ]; then
        STATUS=1
    fi
elif [ "$pg_rc" -gt 1 ]; then
    STATUS=1
fi

# Remove LaunchAgent from every logged-in / background GUI session that might hold it.
UID_LIST=$( (
    /usr/bin/id -u unixnu 2>/dev/null || true
    /usr/bin/stat -f '%u' /dev/console 2>/dev/null || true
    /usr/bin/dscl . -list /Users UniqueID | /usr/bin/awk '$2 ~ /^[0-9]+$/ && $2 >= 500 {print $2}'
    echo 0
) | /usr/bin/sort -u )
for uid in $UID_LIST; do
    svc_out=$(/bin/launchctl print "gui/${uid}/org.unixnu.sheng-tablet-ui" 2>&1) && svc_rc=0 || svc_rc=$?
    if [ "$svc_rc" -eq 0 ]; then
        /bin/launchctl bootout "gui/${uid}/org.unixnu.sheng-tablet-ui" || STATUS=1
        /bin/launchctl enable "gui/${uid}/org.unixnu.sheng-tablet-ui" || STATUS=1
    elif ! launchctl_is_missing "$svc_rc" "$svc_out"; then
        echo "$svc_out" >&2
        STATUS=1
    fi
done

/bin/rm -f /Library/LaunchAgents/org.unixnu.sheng-tablet-ui.plist || STATUS=1
/bin/rm -rf /Applications/ShengTabletUI.app || STATUS=1
/bin/rm -f /usr/local/bin/sheng-hid-probe /usr/local/bin/sheng-hid-probe-ent || STATUS=1
/bin/rm -f /Library/Preferences/com.apple.keyboardtype.plist~ || STATUS=1

# Keep custom UserDefaults harmless, remove app support artifacts.
for home in /Users/*; do
    [ -d "$home/Library/Preferences" ] || continue
    /bin/rm -f "$home/Library/Preferences/org.unixnu.sheng-tablet-ui.plist" || STATUS=1
done

/bin/rm -rf /Library/ShengTabletUI || STATUS=1

if [ "$STATUS" -ne 0 ]; then
    /bin/echo "卸载过程中存在错误，请检查上方输出。" >&2
    exit "$STATUS"
fi

/bin/echo "已卸载 ShengTabletUI（虚拟键盘 App、LaunchAgent 与辅助命令行工具均已移除）。"
/bin/echo "注：/Library/Preferences/com.apple.keyboardtype.plist 中针对虚拟键盘的键值保留无副作用。"
exit 0
