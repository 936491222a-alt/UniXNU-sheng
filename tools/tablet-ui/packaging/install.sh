#!/bin/sh
# Userspace companion installer for ShengTabletUI (Route B1 ready; works standalone too).
# Writes ONLY:
#   /Applications/ShengTabletUI.app
#   /Library/LaunchAgents/org.unixnu.sheng-tablet-ui.plist
#   /Library/Preferences/com.apple.keyboardtype.plist (entry for virtual keyboard 1-1575-0 -> ANSI 40)
#   /usr/local/bin/sheng-hid-probe
#   /Library/ShengTabletUI/uninstall.sh
# Never touches kernel, boot partitions, fastboot, or authdb.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "$(id -u)" != "0" ]; then
    echo "请用 sudo 运行: sudo $HERE/install.sh" >&2
    exit 1
fi

APP_NAME="ShengTabletUI.app"
LABEL="org.unixnu.sheng-tablet-ui"
PLIST_DST="/Library/LaunchAgents/${LABEL}.plist"

launchctl_is_missing() {
    rc=$1
    out=$2
    if [ "$rc" -eq 113 ]; then
        return 0
    fi
    printf '%s\n' "$out" | /usr/bin/grep -qE 'Could not find service|Could not find domain'
}

defaults_delete_if_present() {
    if [ "$1" = "root" ]; then
        out=$(/usr/bin/defaults read "$LABEL" "$2" 2>&1) && rc=0 || rc=$?
        if [ "$rc" -eq 0 ]; then
            /usr/bin/defaults delete "$LABEL" "$2"
        elif ! printf '%s\n' "$out" | /usr/bin/grep -q 'does not exist'; then
            echo "$out" >&2
            return "$rc"
        fi
    else
        out=$(/usr/bin/sudo -u "$1" /usr/bin/defaults read "$LABEL" "$2" 2>&1) && rc=0 || rc=$?
        if [ "$rc" -eq 0 ]; then
            /usr/bin/sudo -u "$1" /usr/bin/defaults delete "$LABEL" "$2"
        elif ! printf '%s\n' "$out" | /usr/bin/grep -q 'does not exist'; then
            echo "$out" >&2
            return "$rc"
        fi
    fi
}

pkill_if_running() {
    pg_rc=0
    /usr/bin/pgrep -x "$1" >/dev/null 2>&1 || pg_rc=$?
    if [ "$pg_rc" -eq 0 ]; then
        /usr/bin/pkill -x "$1"
        if [ -n "${2:-}" ]; then
            sleep "$2"
        fi
    elif [ "$pg_rc" -ne 1 ]; then
        echo "pgrep -x $1 failed (rc=$pg_rc)" >&2
        return "$pg_rc"
    fi
    return 0
}

echo "==> [1/5] Installing ${APP_NAME} to /Applications (root:wheel, atomic)"
STAGE_DIR=$(/usr/bin/mktemp -d "/Applications/.${APP_NAME}.stage.XXXXXX")
BACKUP_DIR=""
INSTALL_COMMITTED=0
CLEANUP_DONE=0
cleanup_stage() {
    rc=$?
    [ "$CLEANUP_DONE" -eq 1 ] && return "$rc"
    CLEANUP_DONE=1
    trap '' EXIT INT TERM
    if [ "$INSTALL_COMMITTED" -ne 1 ] && [ -n "${BACKUP_DIR:-}" ] && [ -d "$BACKUP_DIR/$APP_NAME" ]; then
        if [ -d "/Applications/$APP_NAME" ] && [ ! -L "/Applications/$APP_NAME" ]; then
            # Replace partially installed new bundle with previous backup.
            FAIL_DIR=$(/usr/bin/mktemp -d "/Applications/.${APP_NAME}.failed.XXXXXX" 2>/dev/null || echo "")
            if [ -n "$FAIL_DIR" ] && /bin/mv "/Applications/$APP_NAME" "$FAIL_DIR/$APP_NAME" 2>/dev/null; then
                if /bin/mv "$BACKUP_DIR/$APP_NAME" "/Applications/$APP_NAME" 2>/dev/null; then
                    /bin/rm -rf "$FAIL_DIR" "$BACKUP_DIR"
                    BACKUP_DIR=""
                else
                    /bin/mv "$FAIL_DIR/$APP_NAME" "/Applications/$APP_NAME" 2>/dev/null || true
                    /bin/rm -rf "$FAIL_DIR"
                    echo "WARNING: rollback failed; original backup preserved at $BACKUP_DIR/$APP_NAME" >&2
                fi
            else
                echo "WARNING: rollback failed; original backup preserved at $BACKUP_DIR/$APP_NAME" >&2
            fi
        elif [ ! -e "/Applications/$APP_NAME" ]; then
            if /bin/mv "$BACKUP_DIR/$APP_NAME" "/Applications/$APP_NAME" 2>/dev/null; then
                /bin/rm -rf "$BACKUP_DIR"
                BACKUP_DIR=""
            else
                echo "WARNING: restore failed; original backup preserved at $BACKUP_DIR/$APP_NAME" >&2
            fi
        else
            echo "WARNING: /Applications/$APP_NAME unexpected state; original backup preserved at $BACKUP_DIR/$APP_NAME" >&2
        fi
    elif [ "$INSTALL_COMMITTED" -eq 1 ] && [ -n "${BACKUP_DIR:-}" ] && [ -d "$BACKUP_DIR" ]; then
        /bin/rm -rf "$BACKUP_DIR"
        BACKUP_DIR=""
    fi
    [ -n "${STAGE_DIR:-}" ] && [ -d "$STAGE_DIR" ] && /bin/rm -rf "$STAGE_DIR"
    return "$rc"
}
trap cleanup_stage EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
/bin/chmod 700 "$STAGE_DIR"
/usr/sbin/chown root:wheel "$STAGE_DIR"
/usr/bin/ditto "$HERE/$APP_NAME" "$STAGE_DIR/$APP_NAME"
# Reject any symlink inside the staged app bundle before chown/chmod/codesign.
if [ -n "$(/usr/bin/find "$STAGE_DIR/$APP_NAME" -type l -print)" ]; then
    echo "Refusing app bundle containing symlinks: $STAGE_DIR/$APP_NAME" >&2
    exit 1
fi
# Normalize ownership/permissions/ACLs strictly (no silent fallback) so no non-root user
# can tamper with the LoginWindow app.
/usr/sbin/chown -Rh root:wheel "$STAGE_DIR/$APP_NAME"
/bin/chmod -RN "$STAGE_DIR/$APP_NAME"
if /bin/ls -leR "$STAGE_DIR/$APP_NAME" | /usr/bin/grep -qE '^ [0-9]+:'; then
    echo "ACL entries remained on $STAGE_DIR/$APP_NAME after chmod -RN" >&2
    exit 1
fi
/bin/chmod -R go-w "$STAGE_DIR/$APP_NAME"
/bin/chmod 755 "$STAGE_DIR/$APP_NAME" \
    "$STAGE_DIR/$APP_NAME/Contents" \
    "$STAGE_DIR/$APP_NAME/Contents/MacOS" \
    "$STAGE_DIR/$APP_NAME/Contents/MacOS/ShengTabletUI"
if [ -n "$(/usr/bin/find "$STAGE_DIR/$APP_NAME" -perm +022 -print)" ]; then
    echo "Group/other-writable files remained in $STAGE_DIR/$APP_NAME" >&2
    exit 1
fi
/usr/bin/codesign --verify --strict --deep "$STAGE_DIR/$APP_NAME"
if [ -L "/Applications/$APP_NAME" ]; then
    echo "Refusing to replace symlink at /Applications/$APP_NAME" >&2
    exit 1
fi
pkill_if_running ShengTabletUI 1
if [ -d "/Applications/$APP_NAME" ]; then
    BACKUP_DIR=$(/usr/bin/mktemp -d "/Applications/.${APP_NAME}.backup.XXXXXX")
    /bin/chmod 700 "$BACKUP_DIR"
    /usr/sbin/chown root:wheel "$BACKUP_DIR"
    /bin/mv "/Applications/$APP_NAME" "$BACKUP_DIR/$APP_NAME"
fi
if ! /bin/mv "$STAGE_DIR/$APP_NAME" "/Applications/$APP_NAME"; then
    exit 1
fi
/bin/rm -rf "$STAGE_DIR"
STAGE_DIR=""
/bin/rm -f /usr/local/bin/sheng-hid-probe-ent

echo "==> [2/5] Installing probe tool to /usr/local/bin"
/bin/mkdir -p /usr/local/bin
/usr/bin/install -m 755 -o root -g wheel "$HERE/bin/sheng-hid-probe" /usr/local/bin/sheng-hid-probe

echo "==> [3/5] Configuring keyboardtype and default vkbd backend"
KBPLIST=/Library/Preferences/com.apple.keyboardtype.plist
pb_out=$(/usr/libexec/PlistBuddy -c 'Print :keyboardtype' "$KBPLIST" 2>&1) && pb_rc=0 || pb_rc=$?
if [ "$pb_rc" -ne 0 ]; then
    if printf '%s\n' "$pb_out" | /usr/bin/grep -qE "Does Not Exist|File Doesn't Exist"; then
        /usr/libexec/PlistBuddy -c 'Add :keyboardtype dict' "$KBPLIST"
    else
        echo "$pb_out" >&2
        exit "$pb_rc"
    fi
fi
pb_out=$(/usr/libexec/PlistBuddy -c 'Print :keyboardtype:1-1575-0' "$KBPLIST" 2>&1) && pb_rc=0 || pb_rc=$?
if [ "$pb_rc" -eq 0 ]; then
    /usr/libexec/PlistBuddy -c 'Set :keyboardtype:1-1575-0 40' "$KBPLIST"
elif printf '%s\n' "$pb_out" | /usr/bin/grep -qE "Does Not Exist|File Doesn't Exist"; then
    /usr/libexec/PlistBuddy -c 'Add :keyboardtype:1-1575-0 integer 40' "$KBPLIST"
else
    echo "$pb_out" >&2
    exit "$pb_rc"
fi
pkill_if_running KeyboardSetupAssistant
defaults_delete_if_present root ShengKeyboardBackend

echo "==> [4/5] Installing LaunchAgent ($PLIST_DST)"
/usr/bin/install -m 644 -o root -g wheel "$HERE/$LABEL.plist" "$PLIST_DST"

/bin/mkdir -p /Library/ShengTabletUI
/usr/sbin/chown root:wheel /Library/ShengTabletUI
/bin/chmod 755 /Library/ShengTabletUI
/usr/bin/install -m 755 -o root -g wheel "$HERE/uninstall.sh" /Library/ShengTabletUI/uninstall.sh

echo "==> [5/5] Starting LaunchAgent in console GUI and LoginWindow sessions"
CONSOLE_USER=$(/usr/bin/stat -f %Su /dev/console 2>/dev/null || echo "")
CONSOLE_UID=""
if [ "$CONSOLE_USER" != "root" ] && [ -n "$CONSOLE_USER" ]; then
    CONSOLE_UID=$(/usr/bin/id -u "$CONSOLE_USER")
    defaults_delete_if_present "$CONSOLE_USER" ShengKeyboardBackend
    /usr/bin/sudo -u "$CONSOLE_USER" /usr/bin/defaults write "$LABEL" ShengKeyboardBackend -string vkbd
fi
ACTIVE_GUI_UID="${CONSOLE_UID:-0}"
pkill_if_running ShengTabletUI
# bootout marks the label disabled in disabled.<uid>.plist, so always run enable AFTER bootout/bootstrap
# for every user domain and gui/0; otherwise future cold boots and loginwindow sessions skip auto-load.
UID_LIST=$( (
    [ -n "$CONSOLE_UID" ] && echo "$CONSOLE_UID"
    /usr/bin/dscl . -list /Users UniqueID | /usr/bin/awk '$2 ~ /^[0-9]+$/ && $2 >= 500 {print $2}'
    echo 0
) | /usr/bin/sort -u )
for u in $UID_LIST; do
    uh=""
    for h in /Users/*; do
        [ -d "$h" ] || continue
        if [ "$(/usr/bin/stat -f %u "$h" 2>/dev/null || echo "")" = "$u" ]; then
            uh="$h"
            break
        fi
    done
    if [ -n "$uh" ]; then
        /bin/rm -f "$uh/Library/LaunchAgents/$LABEL.plist"
    fi
    svc_out=$(/bin/launchctl print "gui/$u/$LABEL" 2>&1) && svc_rc=0 || svc_rc=$?
    if [ "$svc_rc" -eq 0 ]; then
        /bin/launchctl bootout "gui/$u/$LABEL"
    elif ! launchctl_is_missing "$svc_rc" "$svc_out"; then
        echo "$svc_out" >&2
        exit "$svc_rc"
    fi
    dom_out=$(/bin/launchctl print "gui/$u" 2>&1) && dom_rc=0 || dom_rc=$?
    if [ "$dom_rc" -eq 0 ]; then
        /bin/launchctl enable "gui/$u/$LABEL"
        /bin/launchctl bootstrap "gui/$u" "$PLIST_DST"
        /bin/launchctl enable "gui/$u/$LABEL"
    elif launchctl_is_missing "$dom_rc" "$dom_out"; then
        if [ "$u" = "$ACTIVE_GUI_UID" ]; then
            echo "$dom_out" >&2
            exit "$dom_rc"
        fi
        en_out=$(/bin/launchctl enable "gui/$u/$LABEL" 2>&1) && en_rc=0 || en_rc=$?
        if [ "$en_rc" -ne 0 ] && ! launchctl_is_missing "$en_rc" "$en_out"; then
            echo "$en_out" >&2
            exit "$en_rc"
        fi
    else
        echo "$dom_out" >&2
        exit "$dom_rc"
    fi
done
/bin/rm -f /tmp/sheng-tablet-ui.log /tmp/sheng-tablet-ui.err
INSTALL_COMMITTED=1
if [ -n "${BACKUP_DIR:-}" ] && [ -d "$BACKUP_DIR" ]; then
    /bin/rm -rf "$BACKUP_DIR"
    BACKUP_DIR=""
fi

cat <<EOF

安装完成（纯用户态部分，未修改任何分区）。

- 点菜单栏图标，查看「按键注入: …」一项：显示「内核 HID (ShengVkbd)」即内核虚拟键盘已接通；
  若仍显示 CGEvent，请把它下面那行灰色小字（内核键盘连接失败原因）发给我。
- 在备忘录点软键盘打字测试；接上键盘保护套时软键盘可按菜单开关自动收起。
- 锁屏输密码：原生锁屏（壁纸界面）不装插件无法覆盖第三方键盘。
  请点菜单「切到登录窗口输密码（自动弹出软键盘）」，进入 Apple 标准登录界面后软键盘会自动弹出。
  （Option+Cmd+K 快捷键只在桌面会话有效。）

卸载：sudo /Library/ShengTabletUI/uninstall.sh
EOF
