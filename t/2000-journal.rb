require './t/case'

# journald listening: each service's setup, run and finish write their
# stdout and stderr to a stream of their own, its header naming the
# service; one with a log link writes to its logger, as before, whose
# own output is labelled with the logger's name
with_fixture "sv_a/run!" => <<EOF_A, "sv_a/setup!" => <<EOF_S, "sv_a/finish!" => <<EOF_F,
#!/bin/sh
echo out
echo err >&2
echo '<3>bad'
exec sleep 100
EOF_A
#!/bin/sh
echo setting up
EOF_S
#!/bin/sh
echo finished $1 $2
EOF_F
             "sv_i@/run!" => <<EOF_I, "sv_i@one/down" => "",
#!/bin/sh
echo instance $1
exec sleep 100
EOF_I
             "sv_l/run!" => <<EOF_L, "sv_l/log=" => "../mylog", "mylog/run!" => <<EOF_M do |svdir|
#!/bin/sh
echo to the logger
exec sleep 100
EOF_L
#!/bin/sh
echo logger up
exec cat > logged
EOF_M
  journal = FakeJournal.new(File.join(svdir, "stdout"))
  ENV["NITRO_JOURNAL"] = journal.path
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    events.poll_for(["UP", "mylog"])

    journal.wait_for("sv_a", "<3>bad\n") ==
      HEADER % ["sv_a", "sv_a"] + "out\nerr\n<3>bad\n" or raise "sv_a's run"
    journal.wait_for("sv_a", "setting up\n") ==
      HEADER % ["sv_a", "sv_a"] + "setting up\n" or raise "sv_a's setup"

    `nitroctl up sv_i@one`
    events.poll_for(["UP", "sv_i@one"])
    journal.wait_for("sv_i@one", "instance one\n") ==
      HEADER % ["sv_i@one", "sv_i@one"] + "instance one\n" or raise "sv_i@one's stream"

    # the log link wins: sv_l's output in mylog's pipe, not the journal
    50.times {
      break  if File.exist?("#{svdir}/mylog/logged") && File.read("#{svdir}/mylog/logged") == "to the logger\n"
      sleep 0.1
    }
    File.read("#{svdir}/mylog/logged") == "to the logger\n"  or raise "sv_l's log"
    journal.streams_of("sv_l").empty?  or raise "sv_l on the journal"
    journal.wait_for("mylog", "logger up\n")

    `nitroctl down sv_a`
    events.poll_for(["DOWN", "sv_a"])
    journal.wait_for("sv_a", "finished -1 15\n") ==
      HEADER % ["sv_a", "sv_a"] + "finished -1 15\n" or raise "sv_a's finish"
  }
end
