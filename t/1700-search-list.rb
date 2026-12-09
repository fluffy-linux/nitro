require './t/case'

def wait_for_file(path, want)
  50.times {
    return  if File.exist?(path) && File.read(path) == want
    sleep 0.1
  }
  raise "#{path} is not #{want}"
end

# a search list: every */nitro, then etc; of two sv_c, etc's
with_fixture "pkg_a/nitro/sv_a/run!" => <<EOF_A, "pkg_a/nitro/sv@/run!" => <<EOF_T,
#!/bin/sh
exec sleep 100
EOF_A
#!/bin/sh
echo $1 > ../../../which_$1
exec sleep 100
EOF_T
             "pkg_b/nitro/sv_c/run!" => <<EOF_C, "etc/sv_c/run!" => <<EOF_C2,
#!/bin/sh
echo pkg > ../../../which_c
exec sleep 100
EOF_C
#!/bin/sh
echo etc > ../../which_c
exec sleep 100
EOF_C2
             "etc/sv@one/down" => "" do |svdir|
  testcase("'#{svdir}/*/nitro:#{svdir}/etc'") { |events|
    events.poll_for(["UP", "sv_a"])
    events.poll_for(["UP", "sv_c"])
    wait_for_file("#{svdir}/which_c", "etc\n")

    # an instance in etc, down there, of pkg_a's template
    `nitroctl` =~ /DOWN sv@one/  or raise "sv@one not down"
    `nitroctl up sv@one`
    events.poll_for(["UP", "sv@one"])
    wait_for_file("#{svdir}/which_one", "one\n")

    # etc's sv_c gone: the package's, after a rescan and a restart
    `rm -r #{svdir}/etc/sv_c #{svdir}/which_c`
    `nitroctl rescan`
    `nitroctl restart sv_c`
    wait_for_file("#{svdir}/which_c", "pkg\n")

    # a new directory the list matches: its service starts on rescan
    `mkdir -p #{svdir}/pkg_d/nitro/sv_d`
    `cp #{svdir}/pkg_a/nitro/sv_a/run #{svdir}/pkg_d/nitro/sv_d/run`
    `nitroctl rescan`
    events.poll_for(["UP", "sv_d"])

    # a directory gone: its services stop
    `mv #{svdir}/pkg_a/nitro #{svdir}/pkg_a/gone`
    `nitroctl rescan`
    events.poll_for(["DOWN", "sv_a"])
    `nitroctl` =~ /sv_a/  and raise "sv_a was not zapped"
  }
end
