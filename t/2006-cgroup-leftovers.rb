require './t/case'

# What a service's processes leave in its cgroup (a child that escaped
# its run or setup) is killed once they're gone, by cgroup.kill, and the
# service is down, or starts again, only once the cgroup is empty: on
# nitroctl down, on a restart, on a respawn after a crash, after a setup
# that failed and on a down during setup; one line logged for each.  Not
# with a keep-leftovers file.  A leftover SIGKILL can't end (a write to
# a frozen file system: uninterruptible) is waited for 7 s, logged, and
# left in the cgroup, which is kept; what the service is asked
# meanwhile decides what follows; a Reexec while nitro waits leaves the
# next nitro waiting, or finding it gone.  As root, with cgroup2 and an
# ext4 image to freeze (a cgroup and a mount of this test's own).
def cgroup_of(pid)
  File.read("/proc/#{pid}/cgroup")[/^0::(.*)$/, 1]
end

def wait_for(what, tenths=50)
  tenths.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in #{tenths / 10} s"
end

# alive: PID a process that is not a zombie
def alive(pid)
  File.read("/proc/#{pid}/stat")[/\) (.)/, 1] != "Z"
rescue Errno::ENOENT, Errno::ESRCH
  false
end

if Process.uid != 0 || `stat -fc %T /sys/fs/cgroup`.chomp != "cgroup2fs" ||
   !system("command -v mkfs.ext4 fsfreeze > /dev/null")
  puts "skipped: not root, no cgroup2, or no mkfs.ext4 and fsfreeze"
  exit 0
end

own = cgroup_of($$)
base = "#{own}/nitro-test-#{$$}-#{rand(1 << 32)}"
root = "/sys/fs/cgroup#{base}"
Dir.mkdir(root)
at_exit {
  20.times {
    Dir.glob("#{root}/*/").each { |d|
      Dir.glob("#{d}*/").each { |e| Dir.rmdir(e) rescue nil }
      Dir.rmdir(d) rescue nil
    }
    Dir.rmdir(root) rescue nil
    break  unless File.exist?(root)
    sleep 0.1
  }
}

# a file system to freeze, in this test's mount namespace (the
# caller's, unshare --mount)
fsdir = Dir.mktmpdir("nitro-frozen-")
at_exit {
  system("fsfreeze", "-u", "#{fsdir}/m", err: File::NULL)
  system("umount", "#{fsdir}/m", err: File::NULL)
  FileUtils.remove_entry(fsdir)
}
Dir.mkdir("#{fsdir}/m")
system("truncate -s 8M #{fsdir}/img && mkfs.ext4 -q #{fsdir}/img && " \
       "mount -o loop #{fsdir}/img #{fsdir}/m")  or raise "can't mount an ext4 image"
frozen = "#{fsdir}/m"

# nitro's messages (its stderr) into a file of their own
log = "#{fsdir}/nitro.log"
STDERR.reopen(log, "w")
at_exit { puts "--- nitro's log", File.read(log) }
def logged(log, line)
  File.read(log).include?(line)
end

# sv_a's setup notes whether the child its last run left is still
# alive as it starts again: it must not be
with_fixture "sv_a/setup!" => <<EOF_S, "sv_a/run!" => <<EOF_A,
#!/bin/sh
if test -s ../a.child && grep -q '^State:.*[^Z] (' /proc/$(cat ../a.child)/status 2>/dev/null
then
  echo alive >> ../a.setup
else
  echo gone >> ../a.setup
fi
EOF_S
#!/bin/sh
sleep 100 &
echo $! > ../a.child
exec sleep 100
EOF_A
             "sv_k/run!" => <<EOF_K, "sv_k/keep-leftovers" => "",
#!/bin/sh
sleep 100 &
echo $! > ../k.child
exec sleep 100
EOF_K
             "sv_s/down" => "", "sv_s/setup!" => <<EOF_SF, "sv_s/run!" => "",
#!/bin/sh
sleep 100 &
echo $! >> ../s.child
exit 1
EOF_SF
             "sv_w/down" => "", "sv_w/setup!" => <<EOF_W, "sv_w/run!" => "",
#!/bin/sh
sleep 100 &
echo $! > ../w.child
exec sleep 100
EOF_W
             "sv_f/down" => "", "sv_f/setup!" => <<EOF_F, "sv_f/run!" => "",
#!/bin/sh
sh -c 'echo x > #{frozen}/y' &
echo $! >> ../f.child
until grep -q '^State:.[DZ]' /proc/$!/status 2>/dev/null || ! test -e /proc/$!; do sleep 0.05; done
exit 111
EOF_F
             "sv_d/down" => "", "sv_d/run!" => <<EOF_D do |svdir|
#!/bin/sh
sh -c 'echo x > #{frozen}/x' &
echo $! > ../d.child
exec sleep 100
EOF_D
  ENV["NITRO_CGROUP"] = root
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    events.poll_for(["UP", "sv_k"])
    acg = "#{root}/system.slice/sv_a.service"

    # down: its child killed before it is DOWN, the cgroup removed
    child = File.read("#{svdir}/a.child").to_i
    cgroup_of(child) == "#{base}/system.slice/sv_a.service"  or raise "sv_a's child not in its cgroup"
    events.with_lock { events.clear }
    `nitroctl down sv_a`
    events.poll_for(["DOWN", "sv_a"])
    alive(child)  and raise "sv_a's child alive after DOWN"
    File.exist?(acg)  and raise "sv_a's cgroup kept"
    logged(log, "- nitro: sv_a: killed 1 leftover processes\n")  or raise "no kill logged for sv_a"
    puts "down: the leftover child killed, logged, the cgroup removed"

    # restart: the next setup runs with the last child gone
    File.unlink("#{svdir}/a.child")
    `nitroctl up sv_a`
    events.poll_for(["UP", "sv_a"])
    wait_for("sv_a's child") { File.size?("#{svdir}/a.child") }
    child = File.read("#{svdir}/a.child").to_i
    a = `nitroctl pidof sv_a`.to_i
    `nitroctl restart sv_a`
    wait_for("sv_a restarted") { (b = `nitroctl pidof sv_a`.to_i) > 0 && b != a }
    File.readlines("#{svdir}/a.setup").last == "gone\n"  or raise "sv_a restarted with its last child alive"
    alive(child)  and raise "sv_a's child alive after its restart"
    puts "restart: started again with the leftover gone"

    # respawn after a crash: the same
    wait_for("sv_a's new child") { File.read("#{svdir}/a.child").to_i != child }
    child = File.read("#{svdir}/a.child").to_i
    a = `nitroctl pidof sv_a`.to_i
    Process.kill("KILL", a)
    wait_for("sv_a respawned") { (b = `nitroctl pidof sv_a`.to_i) > 0 && b != a }
    File.readlines("#{svdir}/a.setup").last == "gone\n"  or raise "sv_a respawned with its last child alive"
    alive(child)  and raise "sv_a's child alive after its respawn"
    File.readlines("#{svdir}/a.setup").count("alive\n") == 0  or raise "a setup saw a leftover"
    puts "respawn: started again with the leftover gone"

    # keep-leftovers: the child left running, the cgroup kept
    kcg = "#{root}/system.slice/sv_k.service"
    kchild = File.read("#{svdir}/k.child").to_i
    `nitroctl down sv_k`
    events.poll_for(["DOWN", "sv_k"])
    alive(kchild)  or raise "sv_k's child killed"
    File.directory?(kcg)  or raise "sv_k's cgroup removed with its child in it"
    logged(log, "sv_k: killed")  and raise "sv_k's child killed"
    Process.kill("KILL", kchild)
    puts "keep-leftovers: the child kept, in the cgroup"

    # a setup that fails: what it left killed before it runs again
    `nitroctl up sv_s`
    wait_for("sv_s's setup failed twice") { File.readlines("#{svdir}/s.child").size >= 2 rescue false }
    schild = File.readlines("#{svdir}/s.child").first.to_i
    alive(schild)  and raise "sv_s's first setup's child alive"
    logged(log, "- nitro: sv_s: killed 1 leftover processes\n")  or raise "no kill logged for sv_s"
    `nitroctl down sv_s`
    events.poll_for(["DOWN", "sv_s"])
    puts "setup failed: its leftover killed before it ran again"

    # down during setup: what setup left killed before it is DOWN
    `nitroctl up sv_w`
    wait_for("sv_w's setup") { File.size?("#{svdir}/w.child") }
    wchild = File.read("#{svdir}/w.child").to_i
    events.with_lock { events.clear }
    `nitroctl down sv_w`
    events.poll_for(["DOWN", "sv_w"])
    alive(wchild)  and raise "sv_w's setup's child alive after DOWN"
    puts "down during setup: its leftover killed"

    # a leftover SIGKILL can't end, a write to a frozen file system:
    # waited for 7 s, logged, left, the cgroup kept; asked meanwhile to
    # be up, down or restarted, the service is still stopping, and
    # what follows is the last of those
    dcg = "#{root}/system.slice/sv_d.service"
    state_of = lambda { |sv| `nitroctl list`[/^(\S+) #{sv} /, 1] }
    stuck = "- nitro: sv_d: leftover processes alive after SIGKILL, its cgroup kept\n"
    d_in_d = lambda {
      File.unlink("#{svdir}/d.child")  rescue nil
      system("fsfreeze", "-f", frozen)  or raise "can't freeze"
      `nitroctl up sv_d`
      events.poll_for(["UP", "sv_d"])
      wait_for("sv_d's child") { File.size?("#{svdir}/d.child") }
      c = File.read("#{svdir}/d.child").to_i
      wait_for("sv_d's child in D") { File.read("/proc/#{c}/stat")[/\) (.)/, 1] == "D" }
      events.with_lock { events.clear }
      c
    }
    thaw = lambda { |c|
      system("fsfreeze", "-u", frozen)  or raise "can't thaw"
      wait_for("sv_d's child gone") { !alive(c) }
    }
    dchild = d_in_d.call
    t0 = Time.now
    `nitroctl fast-stop sv_d`
    wait_for("sv_d's leftover killed") { logged(log, "sv_d: killed") }
    state = lambda { state_of.call("sv_d") }
    `nitroctl up sv_d`
    state.call == "RESTART"  or raise "sv_d not to restart after up: #{state.call}"
    `nitroctl fast-stop sv_d`
    state.call == "SHUTDOWN"  or raise "sv_d not to stop after down: #{state.call}"
    restart = Process.spawn("nitroctl", "restart", "sv_d")  # waits for UP
    wait_for("sv_d to restart after restart") { state.call == "RESTART" }
    Process.kill("TERM", restart)
    Process.wait(restart)
    `nitroctl fast-stop sv_d`
    state.call == "SHUTDOWN"  or raise "sv_d not to stop after down: #{state.call}"
    events.poll_for(["DOWN", "sv_d"])
    waited = Time.now - t0
    (6.5..12).include?(waited)  or raise "sv_d down after #{waited} s, not 7"
    alive(dchild)  or raise "sv_d's child not stuck"
    File.directory?(dcg)  or raise "sv_d's cgroup removed with its child in it"
    logged(log, stuck)  or raise "the stuck child not logged"
    thaw.call(dchild)
    puts "stuck: down after #{waited.round(1)} s, logged, the cgroup kept"

    # failed for good (setup's 111) with a leftover stuck: up meanwhile
    # starts it again once the leftover is gone
    system("fsfreeze", "-f", frozen)  or raise "can't freeze"
    `nitroctl up sv_f`
    wait_for("sv_f's setup's child") { File.size?("#{svdir}/f.child") }
    fchild = File.read("#{svdir}/f.child").to_i
    wait_for("sv_f's setup's child in D") { File.read("/proc/#{fchild}/stat")[/\) (.)/, 1] == "D" }
    wait_for("sv_f fatal") { state_of.call("sv_f") == "FATAL" }
    `nitroctl up sv_f`
    state_of.call("sv_f") == "RESTART"  or raise "sv_f not to restart after up: #{state_of.call("sv_f")}"
    thaw.call(fchild)
    wait_for("sv_f's setup again") { File.readlines("#{svdir}/f.child").size == 2 }
    wait_for("sv_f fatal again") { state_of.call("sv_f") == "FATAL" }
    `nitroctl down sv_f`
    puts "fatal while waiting, then up: started again once the leftover was gone"

    # a Reexec while nitro waits: the next nitro waits on, and sv_d is
    # down once its child is gone, not after 7 s
    dchild = d_in_d.call
    t0 = Time.now
    kills = File.read(log).scan("sv_d: killed").size
    `nitroctl fast-stop sv_d`  # down, not waiting for DOWN
    wait_for("sv_d's leftover killed") { File.read(log).scan("sv_d: killed").size > kills }
    system("nitroctl Reexec ./nitro")  or raise "Reexec failed"
    sleep 1
    events.with_lock { events.include?(["DOWN", "sv_d"]) }  and raise "sv_d down with its child stuck"
    thaw.call(dchild)
    events.poll_for(["DOWN", "sv_d"])
    waited = Time.now - t0
    waited < 6  or raise "sv_d down after #{waited} s, the wait lost by the Reexec"
    File.read(log).scan(stuck).size == 1  or raise "logged stuck after a Reexec"
    puts "Reexec while waiting: the next nitro waited on, down after #{waited.round(1)} s"

    # a Reexec asked for as the child dies: the next nitro finds it gone.
    # nitro frozen (cgroup.freeze, a cgroup of its own) while it is asked
    # to re-execute and the child is ended, so that it sees both at
    # once, and takes the Reexec first.
    nitro = `nitroctl info`[/^nitro_pid (\d+)/, 1].to_i
    ncg = "#{root}/nitro"
    Dir.mkdir(ncg)
    File.write("#{ncg}/cgroup.procs", "#{nitro}\n")
    dchild = d_in_d.call
    kills = File.read(log).scan("sv_d: killed").size
    `nitroctl fast-stop sv_d`
    wait_for("sv_d's leftover killed") { File.read(log).scan("sv_d: killed").size > kills }
    File.write("#{ncg}/cgroup.freeze", "1")
    wait_for("nitro frozen") { File.read("#{ncg}/cgroup.events").include?("frozen 1") }
    reexec = Process.spawn("nitroctl", "Reexec", "./nitro")
    sleep 0.5
    thaw.call(dchild)
    wait_for("sv_d's cgroup empty") { File.read("#{dcg}/cgroup.events").include?("populated 0") }
    File.write("#{ncg}/cgroup.freeze", "0")
    Process.wait(reexec)
    $?.success?  or raise "Reexec failed"
    events.poll_for(["DOWN", "sv_d"])
    File.read(log).scan(stuck).size == 1  or raise "logged stuck after a Reexec"
    File.exist?(dcg)  and raise "sv_d's cgroup kept"
    puts "Reexec as the child dies: the next nitro found it gone"
  }
end
