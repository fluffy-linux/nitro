require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

def states
  `nitroctl list`.lines.map { |l| l.split[0, 2].join(" ") }.sort
end

def wait_for(what)
  50.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in 5 s"
end

# nitroctl Reexec: nitro re-executes itself in place, its services kept
# as they are (the same processes, its children still, their state and
# their log pipes); a service added since starts, one gone stops; and a
# re-exec that fails leaves nitro as it was
with_fixture "sv_a/run!" => <<EOF_A, "sv_b/run!" => <<EOF_B,
#!/bin/sh
exec sleep 100
EOF_A
#!/bin/sh
echo before
while ! test -e ../go; do sleep 0.1; done
echo after
exec sleep 100
EOF_B
             "sv_b/log=" => "../logger", "logger/run!" => <<EOF_L,
#!/bin/sh
exec cat >> out.txt
EOF_L
             "sv_c/run!" => <<EOF_C, "sv_c/down" => "",
#!/bin/sh
exec sleep 100
EOF_C
             "sv_e/run!" => <<EOF_E, "one/setup!" => <<EOF_ONE,
#!/bin/sh
exec sleep 100
EOF_E
#!/bin/sh
true
EOF_ONE
             "not-a-program" => "" do |svdir|
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    events.poll_for(["UP", "sv_e"])
    events.poll_for(["UP", "logger"])
    events.poll_for(["ONESHOT", "one"])
    wait_for("before logged") {
      File.read("#{svdir}/logger/out.txt") == "before\n" rescue false
    }

    nitro = `nitroctl info`[/^nitro_pid (\d+)/, 1]
    pids = %w[sv_a sv_b sv_e logger].map { |s| [s, pidof(s)] }.to_h
    was = states

    # sv_d added and sv_e gone since nitro looked
    FileUtils.mkdir_p("#{svdir}/sv_d")
    FileUtils.cp("#{svdir}/sv_a/run", "#{svdir}/sv_d/run")
    FileUtils.rm_r("#{svdir}/sv_e")

    system("nitroctl Reexec ./nitro")  or raise "Reexec failed"

    `nitroctl info`[/^nitro_pid (\d+)/, 1] == nitro  or raise "another nitro"
    %w[sv_a sv_b logger].each { |s|
      pidof(s) == pids[s]  or raise "#{s} restarted: #{pids[s]}, now #{pidof(s)}"
    }
    %w[sv_a sv_b logger].each { |s|
      File.read("/proc/#{pids[s]}/stat").split(") ").last.split[1].to_i == nitro.to_i  or
        raise "#{s} is not nitro's child"
    }
    events.poll_for(["UP", "sv_d"])
    events.poll_for(["DOWN", "sv_e"])
    states == (was - ["UP sv_e"] + ["UP sv_d"]).sort  or raise "states: #{states} (#{was})"

    # sv_b's log pipe, kept: what it writes now reaches the logger
    FileUtils.touch("#{svdir}/go")
    wait_for("after logged") {
      File.read("#{svdir}/logger/out.txt") == "before\nafter\n"
    }

    # the state machine, as it was: a restart, waited for by this nitro
    `nitroctl restart sv_a`
    pidof(sv = "sv_a") != pids["sv_a"]  or raise "#{sv} not restarted"
    `nitroctl list sv_a` =~ /^UP sv_a .*wstatus 15/  or raise "sv_a: #{`nitroctl list sv_a`}"

    # a re-exec that fails, opening the program or executing it: nitro
    # goes on as it was
    system("nitroctl Reexec #{svdir}/no-such-program 2>/dev/null")  and
      raise "Reexec of no program succeeded"
    system("nitroctl Reexec #{svdir}/not-a-program 2>/dev/null")  and
      raise "Reexec of no executable succeeded"
    pidof("sv_b") == pids["sv_b"]  or raise "sv_b restarted by a failed re-exec"
    `nitroctl restart sv_b`
    pidof("sv_b") != pids["sv_b"]  or raise "sv_b not restarted after a failed re-exec"
  }
end
