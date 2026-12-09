require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

def ns(pid)
  File.readlink("/proc/#{pid}/ns/mnt")
end

# Skipped where nitro may not enter another mount namespace (not root,
# not Linux).
unless Process.uid == 0 && File.exist?("/proc/self/ns/mnt")
  puts "skipped: no mount namespace to enter here"
  exit 0
end

# nitroctl Reexec PROGRAM NAMESPACE: nitro re-executes in another mount
# namespace (its program opened by a path through that namespace), its
# services kept in the namespace they started in; a service started
# after runs in nitro's new one; a re-exec that fails leaves nitro in
# its own
with_fixture "sv_a/run!" => <<EOF_A, "not-a-program" => "" do |svdir|
#!/bin/sh
exec sleep 100
EOF_A
  other = Process.spawn("unshare", "--mount", "--propagation", "unchanged",
                        "sleep", "100")
  sleep 0.5
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    nitro = `nitroctl info`[/^nitro_pid (\d+)/, 1].to_i
    mine = ns(nitro)
    a = pidof("sv_a")
    ns(other) != mine  or raise "unshare made no namespace"

    system("nitroctl Reexec #{svdir}/not-a-program /proc/#{other}/ns/mnt 2>/dev/null")  and
      raise "Reexec of no executable succeeded"
    ns(nitro) == mine  or raise "nitro left in another namespace by a failed re-exec"

    FileUtils.mkdir_p("#{svdir}/sv_n")
    File.write("#{svdir}/sv_n/run", <<EOF_N, perm: 0755)
#!/bin/sh
readlink /proc/self/ns/mnt > ns
exec sleep 100
EOF_N
    system("nitroctl Reexec /proc/#{other}/root#{Dir.pwd}/nitro /proc/#{other}/ns/mnt")  or
      raise "Reexec failed"

    ns(nitro) == ns(other)  or raise "nitro is not in the namespace given"
    pidof("sv_a") == a  or raise "sv_a restarted"
    ns(a) == mine  or raise "sv_a left the namespace it started in"
    events.poll_for(["UP", "sv_n"])
    50.times { break  if File.exist?("#{svdir}/sv_n/ns"); sleep 0.1 }
    File.read("#{svdir}/sv_n/ns").chomp == ns(other)  or raise "sv_n not in nitro's new namespace"
  }
  Process.kill("TERM", other)
  Process.wait(other)
end
