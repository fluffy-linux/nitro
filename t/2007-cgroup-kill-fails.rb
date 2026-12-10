require './t/case'

# What a service leaves in its cgroup, if cgroup.kill can't kill it (a
# threaded cgroup, which it refuses): logged, left, and not waited for.
# As root, with cgroup2 (a cgroup of this test's, under its own).
def wait_for(what)
  50.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in 5 s"
end

if Process.uid != 0 || `stat -fc %T /sys/fs/cgroup`.chomp != "cgroup2fs"
  puts "skipped: not root, or no cgroup2"
  exit 0
end

own = File.read("/proc/self/cgroup")[/^0::(.*)$/, 1]
root = "/sys/fs/cgroup#{own}/nitro-test-#{$$}-#{rand(1 << 32)}"
cg = "#{root}/system.slice/sv_t.service"
FileUtils.mkdir_p(cg)
File.write("#{cg}/cgroup.type", "threaded")
at_exit {
  20.times {
    [cg, "#{root}/system.slice", root].each { |d| Dir.rmdir(d) rescue nil }
    break  unless File.exist?(root)
    sleep 0.1
  }
}

logdir = Dir.mktmpdir("nitro-log-")
at_exit { FileUtils.remove_entry(logdir) }
log = "#{logdir}/nitro.log"
STDERR.reopen(log, "w")
at_exit { puts "--- nitro's log", File.read(log) }

with_fixture "sv_t/run!" => <<EOF_T do |svdir|
#!/bin/sh
sleep 100 &
echo $! > ../t.child
exec sleep 100
EOF_T
  ENV["NITRO_CGROUP"] = root
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_t"])
    wait_for("sv_t's child") { File.size?("#{svdir}/t.child") }
    child = File.read("#{svdir}/t.child").to_i
    File.read("#{cg}/cgroup.threads").split.include?(child.to_s)  or raise "sv_t's child not in its cgroup"
    t0 = Time.now
    `nitroctl down sv_t`
    events.poll_for(["DOWN", "sv_t"])
    Time.now - t0 < 5  or raise "waited for what wasn't killed"
    File.exist?("/proc/#{child}")  or raise "sv_t's child gone"
    File.read(log).include?("- nitro: can't kill what sv_t left: errno=95\n")  or raise "not logged"
    Process.kill("KILL", child)
    puts "cgroup.kill refused: logged, the child left, not waited for"
  }
end
