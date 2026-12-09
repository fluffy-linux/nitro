require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

# a service that exits during a re-exec, before the next nitro runs, is
# waited for and handled by it: the program re-executed is a script
# that kills the service and waits until it is a zombie (shell builtins
# alone: the script runs as nitro's process, whose children the service
# is, and must not wait for it), then execs nitro
with_fixture "sv_a/run!" => <<EOF_A do |svdir|
#!/bin/sh
echo $$ > pid
exec sleep 100
EOF_A
  File.write("#{svdir}/reexec", <<EOF_RE, perm: 0755)
#!/bin/sh
read pid < #{svdir}/sv_a/pid
kill -KILL $pid
while true; do
  read line < /proc/$pid/stat
  case "$line" in
  *") Z "*) break ;;
  esac
done
exec #{Dir.pwd}/nitro "$@"
EOF_RE
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    before = pidof("sv_a")

    system("nitroctl Reexec #{svdir}/reexec")  or raise "Reexec failed"

    50.times {
      break  if pidof("sv_a") > 0 && pidof("sv_a") != before
      sleep 0.1
    }
    pidof("sv_a") != before  or raise "sv_a, killed during the re-exec, not restarted"
    `nitroctl list sv_a` =~ /wstatus 9\)/  or raise "sv_a: #{`nitroctl list sv_a`}"
    File.exist?("/proc/#{before}")  and raise "#{before} left a zombie"
  }
end
