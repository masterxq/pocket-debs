# Wi-Fi calling: the service that connects the modem firmware with the WLAN

libbpf = dependency('libbpf', version : '>= 1.3')
clang = find_program('clang')
bpftool = find_program('bpftool', '/usr/sbin/bpftool')

path_bpf = custom_target('path.bpf.o',
  command : [clang, '-O2', '-g', '-Wall', '-target', 'bpf',
             '-I/usr/include/' + run_command(meson.get_compiler('c'), '-print-multiarch', check : true).stdout().strip(),
             '-c', '@INPUT@', '-o', '@OUTPUT@'],
  input : 'path.bpf.c',
  depend_files : 'path-bpf.h',
  output : 'path.bpf.o')

path_skeleton = custom_target('path.skel.h',
  command : [bpftool, 'gen', 'skeleton', '@INPUT@', 'name', 'path'],
  input : path_bpf,
  capture : true,
  output : 'path.skel.h')

executable('81voltd-wlan',
  'awake.c',
  'channels.c',
  'dsd.c',
  'main.c',
  'netlink.c',
  'network.c',
  'qmi.c',
  'wowlan.c',
  path_skeleton,
  c_args : ['-D_GNU_SOURCE'],
  dependencies : [dependency('gio-unix-2.0', version : '>= 2.66'), dependency('libmnl'), dependency('libnm'), libbpf],
  install : true)

configure_file(
  input : '81voltd-wlan.service.in',
  output : '81voltd-wlan.service',
  configuration : { 'bindir' : get_option('prefix') / get_option('bindir') },
  install : true,
  install_dir : get_option('prefix') / 'lib' / 'systemd' / 'system')
