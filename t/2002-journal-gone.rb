require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

# journald gone under a running service that writes: the service keeps
# running, its writes failing (EPIPE), not killed by SIGPIPE; restarted,
# it writes to LOG until journald is back
with_fixture "LOG/run!" => <<EOF_LOG, "sv_t/run!" => <<EOF_T do |svdir|
#!/bin/sh
exec cat > ../log
EOF_LOG
#!/bin/sh
while :; do echo tick; sleep 0.1; done
EOF_T
  journal = FakeJournal.new(File.join(svdir, "stdout"))
  ENV["NITRO_JOURNAL"] = journal.path
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_t"])
    journal.wait_for("sv_t", "tick\ntick\n")
    pid = pidof("sv_t")

    journal.crash
    sleep 1
    pidof("sv_t") == pid  or raise "sv_t died with journald"
    `nitroctl list` =~ /UP sv_t/  or raise "sv_t not up"

    `nitroctl restart sv_t`
    50.times {
      break  if File.exist?("#{svdir}/log") && File.read("#{svdir}/log").include?("tick\n")
      sleep 0.1
    }
    File.read("#{svdir}/log").include?("tick\n")  or raise "sv_t not on LOG"
  }
end
