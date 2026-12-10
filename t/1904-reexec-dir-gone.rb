require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

def ns(pid)
  File.readlink("/proc/#{pid}/ns/mnt")
end

def wait_for(what)
  100.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in 10 s"
end

# A service whose directory is gone from where nitro found it is stopped
# by what that directory holds: its down-signal and its finish.  nitro
# reads them through the directory it started the service from, which
# it keeps open, and a Reexec carries it over.  The service traps its
# down-signal (SIGHUP) and finish writes its arguments; both write into
# the directory the service started in, which the test reads where it
# is now.
with_fixture "sv_a/run!" => <<EOF_RUN, "sv_a/finish!" => <<EOF_FIN, "sv_a/down-signal" => "h\n" do |svdir|
#!/bin/sh
trap 'echo HUP > got; exit 0' HUP
trap 'echo TERM > got; exit 0' TERM
while true; do sleep 0.1; done
EOF_RUN
#!/bin/sh
echo "$@" > finished
EOF_FIN
  testcase(svdir) { |events|
    # Moved away after a Reexec of the same program: the directory goes
    # from the search list, and a rescan stops the service.
    events.poll_for(["UP", "sv_a"])
    system("nitroctl Reexec ./nitro")  or raise "Reexec failed"
    pidof("sv_a") > 0  or raise "sv_a not kept"
    moved = Dir.mktmpdir("nitro-moved-")
    at_exit { FileUtils.remove_entry(moved) }
    gone = "#{moved}/sv_a"
    File.rename("#{svdir}/sv_a", gone)
    system("nitroctl rescan")  or raise "rescan failed"
    wait_for("finish ran") { File.exist?("#{gone}/finished") }
    File.read("#{gone}/got") == "HUP\n"  or
      raise "sv_a stopped by #{File.read("#{gone}/got").chomp}, not its down-signal"
    File.read("#{gone}/finished") == "0 0\n"  or
      raise "finish's arguments: #{File.read("#{gone}/finished")}"
    puts "moved away: SIGHUP, finish 0 0"

    # Gone from the namespace nitro moves into: another mount namespace,
    # private, whose service directory is an empty tmpfs; nitro keeps
    # sv_b, started in its own, and stops it there.  Root and Linux only.
    if Process.uid == 0 && File.exist?("/proc/self/ns/mnt")
      FileUtils.mkdir_p("#{svdir}/sv_b")
      %w[run finish].each { |f|
        FileUtils.cp("#{gone}/#{f}", "#{svdir}/sv_b/#{f}", preserve: true)
      }
      File.write("#{svdir}/sv_b/down-signal", "h\n")
      system("nitroctl up sv_b")
      events.poll_for(["UP", "sv_b"])
      b = pidof("sv_b")
      other = Process.spawn("unshare", "--mount", "--propagation", "private",
                            "sh", "-c", "mount -t tmpfs none #{svdir} && exec sleep 100")
      wait_for("the other namespace") {
        ns(other) != ns($$) && `findmnt -N #{other} -n -o FSTYPE #{svdir}`.chomp == "tmpfs" rescue false
      }
      system("nitroctl Reexec /proc/#{other}/root#{Dir.pwd}/nitro /proc/#{other}/ns/mnt")  or
        raise "Reexec into the other namespace failed"
      nitro = `nitroctl info`[/^nitro_pid (\d+)/, 1].to_i
      ns(nitro) == ns(other)  or raise "nitro is not in the namespace given"
      wait_for("sv_b's finish ran") { File.exist?("#{svdir}/sv_b/finished") }
      File.read("#{svdir}/sv_b/got") == "HUP\n"  or
        raise "sv_b stopped by #{File.read("#{svdir}/sv_b/got").chomp}, not its down-signal"
      File.exist?("/proc/#{b}")  and raise "sv_b still runs"
      puts "gone from nitro's new namespace: SIGHUP, finish ran"
      Process.kill("TERM", other)
      Process.wait(other)
    else
      puts "skipped: no mount namespace to enter here"
    end
  }
end
