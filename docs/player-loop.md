# Player scheduling

The player checks SlimProto control before any audio work. Between checks it
reads at most 8,192 HTTP bytes, offers at most 8,192 encoded bytes to the current
decoder, takes at most 1,024 frames from that decoder and from one converted
tail, and offers at most sixteen blocks of 256 frames to the sink. The control
receive itself reads up to 8,192 bytes and handles the complete messages present
in that read. A queue start still uses the LMS command and the original HTTP
request.

An input or decoder transfer schedules another control check immediately.
Unpaced output can also schedule another check. Paced output spends its clock
deadline and schedules an immediate check if it freed decode room. When no
further transfer can run immediately, the player waits for control, HTTP or discovery
socket readiness, a decoder or sink notification, or the next clock deadline.
It monitors HTTP reads only while there is input space and monitors socket
writes only while a connection or pending bytes need them. Decoder notifications
cover the first output in an empty ring, fresh input space in a full ring, format,
and terminal state. A sink notifies the player after it makes output room or
publishes asynchronous state. The player stops calling a full sink's write
method until the sink signals a change.

The clock supplies discovery, connect and reconnect deadlines, timed pause and
resume, periodic status, and the requested-status rate limit. Paced sinks
receive their bounded output batches on a two-millisecond clock while PCM is
available. Queue successor and crossfade deadlines use the audible timeline.
The STMd fence uses two monotonic milliseconds after STMs, independent of
production speed. Socket and worker notifications can wake the player before
any pending deadline.

A native decoder can finish before the original SlimProto HTTP body. The
player drains that body and writes DSCO before sealing the item. The conversion
wrapper retains this input property. Rows with a validated frame count can
still be published during production.

A sink backed by an independently advancing clock may expose a clock sampling
interval for that clock. Asynchronous sinks should signal state changes
through `notifyProgress()`. Signal handlers can arm shutdown notification
before running the player, then write to that descriptor after setting the
stop flag. Hosts supplying only a stop flag retain a bounded stop check so they
can still terminate a player waiting on an idle connection.
