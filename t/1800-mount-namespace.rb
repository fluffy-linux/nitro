require './t/case'
require 'fiddle'

# Skipped where nitro may not give its services mount namespaces of
# their own (not root, not Linux): they share nitro's there.
def may_unshare?
  return false  unless File.exist?("/proc/self/ns/mnt")
  unshare = Fiddle::Function.new(Fiddle::Handle::DEFAULT["unshare"],
                                 [Fiddle::TYPE_INT], Fiddle::TYPE_INT)
  pid = fork { exit!(unshare.call(0x00020000) == 0 ? 0 : 1) }  # CLONE_NEWNS
  Process.wait(pid)
  $?.success?
end
unless may_unshare?
  puts "skipped: no mount namespace of its own for a service here"
  exit 0
end

# a service's setup, run and finish each in a mount namespace of its
# own; SYS's scripts in nitro's
with_fixture "sv_a/setup!" => <<EOF_SETUP, "sv_a/run!" => <<EOF_RUN,
#!/bin/sh
readlink /proc/self/ns/mnt > ../setup_ns
EOF_SETUP
#!/bin/sh
readlink /proc/self/ns/mnt > ../run_ns
exec sleep 100
EOF_RUN
             "sv_a/finish!" => <<EOF_FINISH, "SYS/setup!" => <<EOF_SYS do |svdir|
#!/bin/sh
readlink /proc/self/ns/mnt > ../finish_ns
EOF_FINISH
#!/bin/sh
readlink /proc/self/ns/mnt > ../sys_ns
EOF_SYS
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    `nitroctl down sv_a`
    events.poll_for(["DOWN", "sv_a"])

    nitro = File.readlink("/proc/self/ns/mnt")  # nitro runs in ours
    ns = lambda { |f| File.read(File.join(svdir, f)).chomp }
    ns["sys_ns"] == nitro  or raise "SYS/setup not in nitro's namespace"
    %w[setup_ns run_ns finish_ns].each { |f|
      ns[f] != nitro  or raise "#{f}: in nitro's namespace"
      ns[f] =~ /\Amnt:\[\d+\]\z/  or raise "#{f}: #{ns[f]}"
    }
  }
end
