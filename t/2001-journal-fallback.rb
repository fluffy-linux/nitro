require './t/case'

def wait_for_line(file, want)
  50.times {
    return  if File.exist?(file) && File.read(file).include?(want)
    sleep 0.1
  }
  raise "#{file}: no #{want.inspect}"
end

# no journald: output goes to LOG, as before, whether the socket is
# missing, refused (journald gone, its file left), or its queue full
# (journald not accepting: connect would block, so it fails at once)
with_fixture "LOG/run!" => <<EOF_LOG, "sv_a/run!" => <<EOF_A do |svdir|
#!/bin/sh
exec cat > ../log
EOF_LOG
#!/bin/sh
echo started $(cat ../round)
exec sleep 100
EOF_A
  path = File.join(svdir, "stdout")
  ENV["NITRO_JOURNAL"] = path
  File.write("#{svdir}/round", "missing\n")
  testcase(svdir) { |events|
    events.poll_for(["UP", "sv_a"])
    wait_for_line("#{svdir}/log", "started missing\n")

    journal = FakeJournal.new(path)
    File.write("#{svdir}/round", "journal\n")
    `nitroctl restart sv_a`
    journal.wait_for("sv_a", "started journal\n")

    journal.crash
    File.write("#{svdir}/round", "refused\n")
    `nitroctl restart sv_a`
    wait_for_line("#{svdir}/log", "started refused\n")

    # a journald that doesn't accept: one connection fills its queue
    File.unlink(path)
    server = UNIXServer.new(path)
    server.listen(0)
    filler = UNIXSocket.new(path)
    File.write("#{svdir}/round", "full\n")
    t = Time.now
    `nitroctl restart sv_a`
    wait_for_line("#{svdir}/log", "started full\n")
    Time.now - t < 5  or raise "a full queue held sv_a up"
    `nitroctl list` =~ /UP sv_a/  or raise "sv_a not up"
    filler.close
    server.close
  }
end
