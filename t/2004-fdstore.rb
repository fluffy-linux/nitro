require './t/case'

def pidof(sv)
  `nitroctl pidof #{sv}`.to_i
end

def wait_for(what)
  50.times {
    return  if yield
    sleep 0.1
  }
  raise "#{what}: not in 5 s"
end

# ticks N: the numbers of the ticks journald took, in order
def ticks(svdir)
  File.read("#{svdir}/jd.log").scan(/^tick (\d+)$/).flatten.map(&:to_i) rescue []
end

def contiguous(t)
  !t.empty? && t == (t.first..t.last).to_a
end

# an fd store: a stand-in for journald (a service with an fdstore file)
# gives nitro each stream it accepts (FDSTORE=1 on NOTIFY_SOCKET) and
# gets them back when it starts again (LISTEN_FDS); a ticker's stream
# so survives the stand-in's kill -9, nothing it wrote lost, the
# ticker not restarted; through a Reexec too; nitroctl down drops them
JD = <<'EOF_JD'
require 'socket'
STDOUT.sync = true
out = File.open("../jd.log", "a")
out.sync = true
n = ENV["LISTEN_PID"].to_i == $$ ? ENV["LISTEN_FDS"].to_i : 0
File.open("../jd.starts", "a") { |f| f.puts n }
notify = Socket.new(:UNIX, :DGRAM)
notify.connect(Socket.sockaddr_un(ENV["NOTIFY_SOCKET"]))
read = lambda { |io| Thread.new { io.each_line { |l| out.write(l) }; io.close } }
(3...3 + n).each { |fd| read.(IO.for_fd(fd, autoclose: true)) }
path = ENV["NITRO_JOURNAL"]
File.unlink(path) rescue nil
srv = UNIXServer.new(path)
loop {
  c = srv.accept
  notify.sendmsg("FDSTORE=1", 0, nil, Socket::AncillaryData.unix_rights(c))
  read.(c)
}
EOF_JD

with_fixture "jd/run!" => "#!/bin/sh\nexec ruby ../jd.rb\n", "jd/fdstore" => "",
             "jd.rb" => JD, "ticker/down" => "", "ticker/run!" => <<EOF_T do |svdir|
#!/bin/sh
i=0
while :; do i=$((i+1)); echo "tick $i"; sleep 0.05; done
EOF_T
  ENV["NITRO_JOURNAL"] = File.join(svdir, "stdout")
  testcase(svdir) { |events|
    events.poll_for(["UP", "jd"])
    wait_for("jd listening") { File.socket?("#{svdir}/stdout") }
    `nitroctl up ticker`
    events.poll_for(["UP", "ticker"])
    wait_for("ticks") { ticks(svdir).size > 5 }
    t = pidof("ticker")

    # kill -9: restarted with the ticker's stream; every tick taken
    Process.kill("KILL", pidof("jd"))
    wait_for("jd restarted") { File.read("#{svdir}/jd.starts").lines.size == 2 }
    File.read("#{svdir}/jd.starts").lines.last == "1\n"  or raise "not 1 fd back: #{File.read("#{svdir}/jd.starts")}"
    n = ticks(svdir).last
    wait_for("ticks after the restart") { ticks(svdir).last > n + 5 }
    contiguous(ticks(svdir))  or raise "ticks lost: #{ticks(svdir)}"
    pidof("ticker") == t  or raise "ticker restarted"

    # through a Reexec, the store carried in the state
    system("nitroctl Reexec ./nitro")  or raise "Reexec failed"
    Process.kill("KILL", pidof("jd"))
    wait_for("jd restarted again") { File.read("#{svdir}/jd.starts").lines.size == 3 }
    File.read("#{svdir}/jd.starts").lines.last == "1\n"  or raise "not 1 fd back after Reexec"
    n = ticks(svdir).last
    wait_for("ticks after the Reexec") { ticks(svdir).last > n + 5 }
    contiguous(ticks(svdir))  or raise "ticks lost after Reexec"

    # a stream that ended is not given back: the ticker restarted, its
    # old stream closed; the next start gets the new one alone
    `nitroctl restart ticker`
    wait_for("the new stream") { File.read("#{svdir}/jd.log").scan(/^ticker\n/).size == 2 }
    sleep 0.3
    Process.kill("KILL", pidof("jd"))
    wait_for("jd restarted a third time") { File.read("#{svdir}/jd.starts").lines.size == 4 }
    File.read("#{svdir}/jd.starts").lines.last == "1\n"  or raise "an ended stream given back: #{File.read("#{svdir}/jd.starts")}"

    # down: the store dropped; the ticker keeps running (its writes
    # fail); started again, jd gets nothing back
    t = pidof("ticker")
    `nitroctl down jd`
    events.poll_for(["DOWN", "jd"])
    sleep 0.5
    pidof("ticker") == t  or raise "ticker died with jd down"
    `nitroctl up jd`
    wait_for("jd up again") { File.read("#{svdir}/jd.starts").lines.size == 5 }
    File.read("#{svdir}/jd.starts").lines.last == "0\n"  or raise "the store kept across down"
  }
end
