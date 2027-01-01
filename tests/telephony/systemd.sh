#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# systemd.sh <command>: the first process of a container. Starts systemd, runs the command when the system is up, prints what
# it wrote and ends with its result.
set -e
mount -o remount,rw /sys/fs/cgroup
mount -t tmpfs tmpfs /run
cat > /usr/local/bin/the-test <<EOF
#!/bin/sh
$1 > /var/log/the-test 2>&1
r=\$?
cat /var/log/the-test > /output
systemctl exit \$r
EOF
chmod +x /usr/local/bin/the-test
cat > /etc/systemd/system/the-test.service <<EOF
[Unit]
After=multi-user.target
[Service]
Type=exec
ExecStart=/usr/local/bin/the-test
EOF
# images of Debian forbid the scripts of packages to start and stop services
rm -f /usr/sbin/policy-rc.d
# this one waits for the modem of a phone
mkdir -p /etc/systemd/system/qcom-modem-setup.service.d
printf '[Service]\nExecStart=\nExecStart=/bin/true\n' > /etc/systemd/system/qcom-modem-setup.service.d/test.conf
mkdir -p /etc/systemd/system/multi-user.target.wants
ln -s ../the-test.service /etc/systemd/system/multi-user.target.wants/
exec /sbin/init --log-target=null > /dev/null 2>&1
