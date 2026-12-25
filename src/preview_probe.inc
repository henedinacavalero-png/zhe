// --preview-probe: deterministic, no camera, D3D device or receiver required.
int RunPreviewProbe() {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) ++failures;
        printf("[preview-probe] %s %s\n", ok ? "PASS" : "FAIL", name);
    };
    preview::Mailbox box;
    preview::FramePair stage, front;
    auto publish = [&](uint64_t epoch, uint64_t id, bool split) {
        stage.w = 2;
        stage.h = 1;
        stage.source = epoch;
        stage.stamp = id;
        stage.beauty.assign(8, uint8_t(id));
        stage.raw.assign(split ? 8 : 0, uint8_t(~id));
        box.Publish(stage);
    };
    publish(1, 1, true);
    box.TakeLatest(front);
    const auto* held = front.beauty.data();
    for (int i = 2; i <= 100; ++i) publish(1, i, true);
    check(front.beauty.data() == held && front.beauty[0] == 1 && front.raw[0] == 254,
          "consumer ownership survives producer burst");
    box.TakeLatest(front);
    box.TakeLatest(front);
    check(front.stamp == 100 && front.beauty[0] == 100 && front.raw[0] == 155,
          "latest pair only, no backlog or torn split");
    publish(1, 101, false);
    box.TakeLatest(front);
    check(front.stamp == 101 && front.raw.empty(), "normal frame drops prior split");
    publish(1, 102, true);
    box.Clear();
    box.TakeLatest(front);
    check(front.stamp == 101, "pending slot cleared");
    publish(1, 103, true);  // old producer finished after the source was detached
    box.TakeLatest(front);
    check(!front.Matches(2, false, false) && !front.Matches(1, true, false) &&
          !front.Matches(1, false, true), "source, orientation and AI fences");
    publish(2, 104, false);
    box.TakeLatest(front);
    check(front.Matches(2, false, false) && front.raw.empty(), "same-size source replacement");

    preview::Pictures pictures;
    pictures.Record(1, 0, true, false, false);
    pictures.Record(1, 20, false, false, false);
    pictures.Record(1, 25, false, false, false);
    pictures.Record(2, 50, false, true, false);
    check(pictures.count == 1 && pictures.lastMs == 20, "no priming, duplicate or placeholder credit");
    preview::Meter meter;
    meter.Sample(50, pictures, false, 400, 0, 30);
    check(meter.state == preview::State::Background, "background not green");
    pictures.Record(3, 80, false, true, true);
    meter.Sample(80, pictures, false, 400, 0, 30);
    check(meter.state == preview::State::Failed, "AI failure not green");
    for (int i = 0; i < 15; ++i) pictures.Record(i + 4, 100 + i * 32, false, false, false);
    meter.Sample(580, pictures, false, 400, 0, 30);
    check(meter.state == preview::State::Live && meter.fps > 28 && meter.fps < 30,
          "render rate independent of idle sender");
    meter.Sample(600, pictures, true, 400, 0, 30);
    check(meter.state == preview::State::Starting && meter.fps == 0, "reset on receiver transition");
    pictures.Record(19, 1100, false, false, false);
    meter.Sample(1100, pictures, true, 415, 0, 30);
    pictures.Record(20, 1600, false, false, false);
    meter.Sample(1600, pictures, true, 425, 0, 30);
    check(meter.fps > 20 && meter.fps < 30, "smooth delivered picture rate");
    meter.Sample(1700, pictures, true, 425, 1000, 30);
    check(meter.state == preview::State::Stalled && meter.fps == 0, "sender freeze");
    meter.Sample(2600, pictures, false, 425, 0, 30);
    check(meter.state == preview::State::Stalled && meter.fps == 0, "render freeze");

    preview::Presentation shown;
    shown.Present(1, 0);
    shown.Present(1, 17);
    shown.Present(0, 40);
    shown.Present(2, 63);
    check(shown.fresh == 2 && shown.over50 == 1 && shown.maxGapMs == 63,
          "redraw and placeholder do not reset preview gap");
    shown.NextWindow();
    shown.Present(2, 80);
    shown.Present(3, 190);
    check(shown.fresh == 1 && shown.over100 == 1 && shown.maxGapMs == 127,
          "slow interval across diagnostic windows");
    printf("[preview-probe] %s failures=%d\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 3 : 0;
}
