require './t/case'

# a cgroup per service, NITRO_CGROUP/system.slice/NAME.service, which
# its setup, run, finish and every process they start are in; SYS in
# nitro's own; removed once the service is down and nothing is left in
# it, kept while something is (sv_a keeps what it leaves: its
# keep-leftovers file; t/2006 kills it).  As root, with cgroup2 (a
# cgroup of this test's, under its own).
def cgroup_of(pid)
  File.read("/proc/#{pid}/cgroup")[/^0::(.*)$/, 1]
end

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

own = cgroup_of($$)
base = "#{own}/nitro-test-#{$$}"
root = "/sys/fs/cgroup#{base}"
Dir.mkdir(root)
at_exit {
  20.times {
    Dir.glob("#{root}/system.slice/*").each { |d| Dir.rmdir(d) rescue nil }
    Dir.rmdir("#{root}/system.slice") rescue nil
    Dir.rmdir(root) rescue nil
    break  unless File.exist?(root)
    sleep 0.1
  }
}

with_fixture "SYS/setup!" => <<EOF_SYS, "sv_a/setup!" => <<EOF_S, "sv_a/run!" => <<EOF_A,
#!/bin/sh
sed -n 's/^0:://p' /proc/self/cgroup > ../sys.cgroup
EOF_SYS
#!/bin/sh
sed -n 's/^0:://p' /proc/self/cgroup > ../a.setup
EOF_S
#!/bin/sh
sleep 100 &
echo $! > ../a.child
exec sleep 100
EOF_A
             "sv_a/keep-leftovers" => "",
             "sv_t@/run!" => <<EOF_T, "_u/run!" => <<EOF_U do |svdir|
#!/bin/sh
exec sleep 100
EOF_T
#!/bin/sh
exec sleep 100
EOF_U
  ENV["NITRO_CGROUP"] = root
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    events.poll_for(["UP", "_u"])
    `nitroctl up sv_t@x`
    events.poll_for(["UP", "sv_t@x"])

    File.read("#{svdir}/sys.cgroup").chomp == own  or raise "SYS not in nitro's cgroup"
    File.read("#{svdir}/a.setup").chomp == "#{base}/system.slice/sv_a.service"  or raise "sv_a's setup"
    a = `nitroctl pidof sv_a`.to_i
    child = File.read("#{svdir}/a.child").to_i
    cgroup_of(a) == "#{base}/system.slice/sv_a.service"  or raise "sv_a's run: #{cgroup_of(a)}"
    cgroup_of(child) == "#{base}/system.slice/sv_a.service"  or raise "sv_a's child"
    cgroup_of(`nitroctl pidof sv_t@x`.to_i) == "#{base}/system.slice/sv_t@x.service"  or raise "sv_t@x"
    cgroup_of(`nitroctl pidof _u`.to_i) == "#{base}/system.slice/__u.service"  or raise "_u not escaped"

    # down, its child left: the cgroup stays; once empty, it goes
    `nitroctl down sv_a`
    events.poll_for(["DOWN", "sv_a"])
    File.directory?("#{root}/system.slice/sv_a.service")  or raise "sv_a's cgroup gone with a process in it"
    Process.kill("KILL", child)
    File.unlink("#{svdir}/a.child")
    `nitroctl up sv_a`
    events.poll_for(["UP", "sv_a"])
    wait_for("sv_a's child again") { File.size?("#{svdir}/a.child") }
    Process.kill("KILL", File.read("#{svdir}/a.child").to_i)
    `nitroctl down sv_a`
    events.poll_for(["DOWN", "sv_a"])
    wait_for("sv_a's cgroup removed") { !File.exist?("#{root}/system.slice/sv_a.service") }
  }
end
