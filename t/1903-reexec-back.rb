require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

def states
  `nitroctl list`.lines.map { |l| l.split[0, 2].join(" ") }.sort
end

def ns(pid)
  File.readlink("/proc/#{pid}/ns/mnt")
end

def environ(pid)
  File.read("/proc/#{pid}/environ").split("\0")
end

def wait_for(what)
  50.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in 5 s"
end

# nitroctl Reexec of a program that can't take nitro's state over, a
# nitro of another state format (this nitro, its STATE_VERSION changed
# in a copy): it goes back to the program that re-executed, in its
# namespace, with the same state, which it was executed again for
# (NITRO_REEXEC_FAILED, in the environment it was given); so nitro is
# as it was, its services the same processes in the same states, their
# log pipes kept, nitroctl exits 1, and a later re-exec works.  Into
# another mount namespace too, where nitro may enter one (root, Linux).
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
             "sv_c/run!" => <<EOF_C, "sv_c/down" => "" do |svdir|
#!/bin/sh
exec sleep 100
EOF_C
  bin = File.binread("nitro")
  version = /nitro-state \d+\0/
  bin.scan(version).size == 1  or raise "no single STATE_VERSION in nitro"
  File.binwrite("#{svdir}/nitro-other",
                bin.sub(version) { |v| v.tr("0-9", "x") })
  File.chmod(0755, "#{svdir}/nitro-other")

  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    events.poll_for(["UP", "logger"])
    wait_for("before logged") {
      File.read("#{svdir}/logger/out.txt") == "before\n" rescue false
    }

    nitro = `nitroctl info`[/^nitro_pid (\d+)/, 1]
    pids = %w[sv_a sv_b logger].map { |s| [s, pidof(s)] }.to_h
    was = states

    as_it_was = lambda { |what|
      `nitroctl info`[/^nitro_pid (\d+)/, 1] == nitro  or raise "#{what}: another nitro"
      pids.each { |s, pid|
        pidof(s) == pid  or raise "#{what}: #{s} restarted: #{pid}, now #{pidof(s)}"
        File.read("/proc/#{pid}/stat").split(") ").last.split[1] == nitro  or
          raise "#{what}: #{s} is not nitro's child"
      }
      states == was  or raise "#{what}: states: #{states} (#{was})"
    }

    went_back = lambda { |what|
      $?.exitstatus == 1  or raise "#{what}: nitroctl Reexec: #{$?}"
      environ(nitro).include?("NITRO_REEXEC_FAILED=1")  or
        raise "#{what}: nitro did not go back"
      as_it_was.(what)
    }

    out = `nitroctl Reexec #{svdir}/nitro-other 2>&1`
    out =~ /did not re-execute/  or raise "nitroctl Reexec: #{out}"
    went_back.("another format")

    # sv_b's log pipe, kept: what it writes now reaches the logger
    FileUtils.touch("#{svdir}/go")
    wait_for("after logged") {
      File.read("#{svdir}/logger/out.txt") == "before\nafter\n"
    }

    # a service started now gets neither NITRO_STATE_FD nor the marker
    `nitroctl up sv_c`
    events.poll_for(["UP", "sv_c"])
    environ(pidof("sv_c")).grep(/^NITRO_(STATE_FD|REEXEC_FAILED)=/).empty?  or
      raise "sv_c: #{environ(pidof("sv_c"))}"
    pids["sv_c"] = pidof("sv_c")
    was = states

    if Process.uid == 0 && File.exist?("/proc/self/ns/mnt")
      other = Process.spawn("unshare", "--mount", "--propagation", "unchanged",
                            "sleep", "100")
      sleep 0.5
      mine = ns(nitro)
      ns(other) != mine  or raise "unshare made no namespace"

      system("nitroctl Reexec /proc/#{other}/root#{svdir}/nitro-other /proc/#{other}/ns/mnt 2>/dev/null")
      went_back.("another format, in a namespace")
      ns(nitro) == mine  or raise "nitro not back in its namespace"
      pids.each_value { |pid|
        ns(pid) == mine  or raise "#{pid} left the namespace it started in"
      }

      Process.kill("TERM", other)
      Process.wait(other)
    else
      puts "skipped: no mount namespace to enter here"
    end

    # gone back, nitro re-executes as before
    system("nitroctl Reexec ./nitro")  or raise "Reexec after going back failed"
    environ(nitro).include?("NITRO_REEXEC_FAILED=1")  and
      raise "re-executed, but still marked as gone back"
    as_it_was.("re-executed")
  }
end
