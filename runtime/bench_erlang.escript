#!/usr/bin/env escript
%%! +S 1:1
%% Equivalent Erlang/OTP benchmark (pinned 1 scheduler, identical workloads to bench_rt.c)

main(_) ->
    io:format("Erlang/OTP ~s Benchmarks (+S 1:1 pinned 1 scheduler)~n",
              [erlang:system_info(otp_release)]),
    bench_pingpong(),
    bench_fanin(),
    bench_selective(),
    bench_churn(),
    bench_binary(),
    bench_footprint(),
    bench_loop().

pong_loop() ->
    receive
        {ping, N, From, Ref} ->
            From ! {Ref, N + 1},
            pong_loop();
        stop -> ok
    end.

call_pong(Pid, N) ->
    Ref = make_ref(),
    Pid ! {ping, N, self(), Ref},
    receive {Ref, Res} -> Res end.

bench_pingpong() ->
    Pong = spawn(fun pong_loop/0),
    lists:foreach(fun(I) -> call_pong(Pong, I) end, lists:seq(1, 10000)),
    N = 200000,
    Sample = 20000,
    T0 = erlang:monotonic_time(nanosecond),
    Lats = pp_loop(Pong, 0, N, Sample, []),
    T1 = erlang:monotonic_time(nanosecond),
    Pong ! stop,
    Sorted = lists:sort(Lats),
    Secs = (T1 - T0) / 1.0e9,
    P50 = lists:nth(Sample div 2, Sorted),
    P99 = lists:nth((Sample * 99) div 100, Sorted),
    P999 = lists:nth((Sample * 999) div 1000, Sorted),
    io:format("  ping_pong     : ~9B msgs/s  (~7B calls/s)  p50=~4Bns  p99=~5Bns  p99.9=~6Bns~n",
              [round((2.0 * N) / Secs), round(N / Secs), P50, P99, P999]).

pp_loop(_Pong, N, N, _Sample, Acc) -> Acc;
pp_loop(Pong, I, N, Sample, Acc) when I < Sample ->
    S0 = erlang:monotonic_time(nanosecond),
    _ = call_pong(Pong, I),
    S1 = erlang:monotonic_time(nanosecond),
    pp_loop(Pong, I + 1, N, Sample, [S1 - S0 | Acc]);
pp_loop(Pong, I, N, Sample, Acc) ->
    _ = call_pong(Pong, I),
    pp_loop(Pong, I + 1, N, Sample, Acc).

send_n(_Sink, 0) -> ok;
send_n(Sink, K) -> Sink ! 1, send_n(Sink, K - 1).

recv_n(0, Sum) -> Sum;
recv_n(K, Sum) -> receive X -> recv_n(K - 1, Sum + X) end.

bench_fanin() ->
    Senders = 100,
    PerSender = 2000,
    Total = Senders * PerSender,
    Self = self(),
    T0 = erlang:monotonic_time(nanosecond),
    lists:foreach(fun(_) -> spawn(fun() -> send_n(Self, PerSender) end) end, lists:seq(1, Senders)),
    Sum = recv_n(Total, 0),
    T1 = erlang:monotonic_time(nanosecond),
    Secs = (T1 - T0) / 1.0e9,
    io:format("  fan_in        : ~9B msgs/s  (sum=~B, ~.2fms)~n",
              [round(Total / Secs), Sum, Secs * 1000.0]).

bench_selective() ->
    Noise = 1000,
    Rounds = 100,
    Self = self(),
    lists:foreach(fun(_) -> Self ! -1 end, lists:seq(1, Noise)),
    T0 = erlang:monotonic_time(nanosecond),
    Lats = [begin
                Want = R,
                Self ! Want,
                S0 = erlang:monotonic_time(nanosecond),
                receive Want -> ok end,
                erlang:monotonic_time(nanosecond) - S0
            end || R <- lists:seq(1, Rounds)],
    T1 = erlang:monotonic_time(nanosecond),
    lists:foreach(fun(_) -> receive -1 -> ok end end, lists:seq(1, Noise)),
    Sorted = lists:sort(Lats),
    Secs = (T1 - T0) / 1.0e9,
    io:format("  selective_scan: ~9B scans/s (1k deferred) p50=~5Bns p99=~6Bns~n",
              [round(Rounds / Secs), lists:nth(Rounds div 2, Sorted), lists:nth((Rounds * 99) div 100, Sorted)]).

bench_churn() ->
    N = 50000,
    Self = self(),
    T0 = erlang:monotonic_time(nanosecond),
    churn_loop(Self, N),
    T1 = erlang:monotonic_time(nanosecond),
    Secs = (T1 - T0) / 1.0e9,
    io:format("  spawn_churn   : ~9B procs/s (~B actors in ~.2fms)~n",
              [round(N / Secs), N, Secs * 1000.0]).

churn_loop(_Self, 0) -> ok;
churn_loop(Self, K) ->
    spawn(fun() -> Self ! 1 end),
    receive 1 -> ok end,
    churn_loop(Self, K - 1).

bin_sink(Done, 0, Bytes) -> Done ! Bytes;
bin_sink(Done, K, Bytes) ->
    receive Bin -> bin_sink(Done, K - 1, Bytes + byte_size(Bin)) end.

bench_binary() ->
    N = 100000,
    Payload = binary:copy(<<90>>, 4096),
    Self = self(),
    Sink = spawn(fun() -> bin_sink(Self, N, 0) end),
    T0 = erlang:monotonic_time(nanosecond),
    bin_send(Sink, Payload, N),
    TotalBytes = receive B -> B end,
    T1 = erlang:monotonic_time(nanosecond),
    Secs = (T1 - T0) / 1.0e9,
    GiBS = (TotalBytes / (1024 * 1024 * 1024)) / Secs,
    io:format("  binary_4KiB   : ~9B msgs/s  (~.2f GiB/s zero-copy)~n",
              [round(N / Secs), GiBS]).

bin_send(_Sink, _Payload, 0) -> ok;
bin_send(Sink, Payload, K) -> Sink ! Payload, bin_send(Sink, Payload, K - 1).

bench_footprint() ->
    N = 5000,
    M0 = erlang:memory(processes),
    Pids = [spawn(fun() -> receive stop -> ok end end) || _ <- lists:seq(1, N)],
    timer:sleep(5),
    M1 = erlang:memory(processes),
    DeltaKB = (M1 - M0) / 1024.0,
    io:format("  idle_footprint: ~5B actors -> +~.2f MiB BEAM proc mem (~.2f KiB/actor)~n",
              [N, DeltaKB / 1024.0, DeltaKB / N]),
    lists:foreach(fun(P) -> P ! stop end, Pids).

compute_loop(0, Acc) -> Acc;
compute_loop(I, Acc) -> compute_loop(I - 1, ((Acc * 3 + I) bxor (Acc bsr 1)) band 16#7fffffffffffffff).

bench_loop() ->
    N = 50000000,
    T0 = erlang:monotonic_time(nanosecond),
    _ = compute_loop(N, 0),
    T1 = erlang:monotonic_time(nanosecond),
    io:format("  compute_50M   : ~.2fms (50M tight loop iters)~n", [(T1 - T0) / 1.0e6]).
