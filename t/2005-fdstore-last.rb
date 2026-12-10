require './t/case'

def wait_for(what)
  100.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in 10 s"
end

# at shutdown, a service with an fd store (journald) is stopped once
# every other service is down, as the log services are: sv_a, slow to
# stop, is done before jd gets its TERM
with_fixture "jd/run!" => <<EOF_JD, "jd/fdstore" => "", "sv_a/run!" => <<EOF_A do |svdir|
#!/bin/sh
trap 'echo jd >> ../order; exit 0' TERM
while :; do sleep 0.05; done
EOF_JD
#!/bin/sh
trap 'sleep 0.5; echo sv_a >> ../order; exit 0' TERM
while :; do sleep 0.05; done
EOF_A
  testcase(svdir) { |events|
    events.poll_for(["UP", "jd"])
    events.poll_for(["UP", "sv_a"])
    Process.kill("TERM", `nitroctl info`[/^nitro_pid (\d+)/, 1].to_i)
    wait_for("both stopped") { File.read("#{svdir}/order").lines.size == 2 rescue false }
    File.read("#{svdir}/order") == "sv_a\njd\n"  or raise "stopped in the order #{File.read("#{svdir}/order").inspect}"
  }
end
