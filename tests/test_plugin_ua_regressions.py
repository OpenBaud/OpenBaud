"""Independent loopback coverage for OPC UA per-item results and subscriptions."""
import argparse
import asyncio
import logging
import time
from pathlib import Path

from asyncua import Client, Server, ua
from test_plugin_ua import Runtime, free_port, mappings

URI = "urn:gateway:test:per-item"
DENIED = ua.StatusCodes.BadUserAccessDenied


def endpoint():
    return f"opc.tcp://127.0.0.1:{free_port()}/test"


def point(key, node=None, namespace=2):
    return dict(key=key, name=key, nodeId=f"ns={namespace};s={node or key}",
                type="int32", writable=True)


async def start(rt, name, role, config, points=None):
    native = dict(protocol="opcua-" + role)
    if points is not None:
        native["points"] = points
    tool = "opcua_write" if role == "client" else "opcua_set_values"
    await rt.request("start", id=name, plugin="ua-regression", native=native, config=config,
                     tools=[dict(name="read_status"), dict(name=tool)])


async def wait_data(rt, name, predicate):
    result = await rt.wait(name, lambda state: state.get("data") and predicate(state["data"]))
    return result["data"]


async def write(rt, name, tool, pairs, expected=200):
    return await rt.request("call", id=name, tool=tool, expected=expected,
                            arguments=dict(values=[dict(key=k, value=v) for k, v in pairs]))


def server_config(url, points):
    return dict(endpointUrl=url, listenAddress="127.0.0.1", maxConnections=4,
                allowedClients=["127.0.0.1/32"], securityMode="None", securityPolicy="None",
                applicationUri="urn:gateway:test:server", namespaceUri=URI,
                allowWrite=True, mappings=points)


async def client_cases(rt):
    upstream = Server()
    await upstream.init()
    url = endpoint()
    upstream.set_endpoint(url)
    upstream.set_security_policy([ua.SecurityPolicyType.NoSecurity])
    ns = await upstream.register_namespace(URI)

    async def variable(key, v, writable=False):
        node = await upstream.nodes.objects.add_variable(ua.NodeId(key, ns), key,
                                                         ua.Variant(v, ua.VariantType.Int32))
        if writable:
            await node.set_writable()
        return node

    a = await variable("a", 10, True)
    b = await variable("b", 20)
    requests = []
    service = upstream.iserver.subscription_service
    create_items = service.create_monitored_items

    async def count_requests(params):
        requests.append([row.RequestedParameters.ClientHandle for row in params.ItemsToCreate])
        return await create_items(params)

    service.create_monitored_items = count_requests
    cfg = dict(endpointUrl=url, securityMode="None", securityPolicy="None", namespaceUri=URI,
               applicationUri="urn:gateway:test:client", intervalMs=100, timeoutMs=2000, subscribe=True)
    async with upstream:
        await start(rt, "sub", "client", cfg, [point("a"), point("missing")])
        await wait_data(rt, "sub", lambda d: d["state"] == "connected"
                        and d["channels"][0]["value"] == 10
                        and d["channels"][1]["statusCode"] == ua.StatusCodes.BadNodeIdUnknown)
        await a.write_value(12, ua.VariantType.Int32)
        await wait_data(rt, "sub", lambda d: d["channels"][0]["value"] == 12 and len(requests) >= 3)
        assert len(requests[0]) == 2 and all(r == requests[0][1:] for r in requests[1:]), requests
        await variable("missing", 30)
        recovered = await wait_data(rt, "sub", lambda d: d["channels"][1]["value"] == 30 and d["ok"])
        assert recovered["errors"] == 0 and recovered["channels"][0]["value"] == 12
        await rt.request("remove", id="sub")
        print("PASS healthy monitor remains live, only missing handle retries and recovers", flush=True)

        await start(rt, "writer", "client", cfg, [point("a"), point("b"), point("alias", "a", 9)])
        await wait_data(rt, "writer", lambda d: d["ok"])

        async def source_write(pairs, delivery, codes):
            accepted = await write(rt, "writer", "opcua_write", pairs)
            d = await wait_data(rt, "writer", lambda d: d.get("lastWrite", {}).get("requestId") == accepted["requestId"]
                                and d["lastWrite"]["delivery"] == delivery)
            assert d["lastWrite"]["statusCodes"] == codes, d["lastWrite"]
            return d["lastWrite"]

        last = await source_write([("a", 41), ("b", 52)], "partially_applied", [0, DENIED])
        assert [await a.read_value(), await b.read_value()] == [41, 20]
        print("PASS mixed write reports Good and BadUserAccessDenied in order", flush=True)
        await write(rt, "writer", "opcua_write", [("a", 61), ("alias", 67)], expected=400)
        status = await rt.request("call", id="writer", tool="read_status", expected=0)
        assert status["lastWrite"] == last and await a.read_value() == 41
        await source_write([("alias", 42)], "server_acknowledged", [0])
        assert await a.read_value() == 42
        print("PASS namespace-resolved duplicate rejected before queue; single alias remains writable", flush=True)

        mapped = [dict(key=k, name=k, type="int32", writable=True, source="instance",
                       sourceInstance="writer", sourceKey=k, maxAgeMs=15000) for k in ("a", "b")]
        front = endpoint()
        await start(rt, "front", "server", server_config(front, mapped))
        await wait_data(rt, "front", lambda d: d["state"] == "listening" and d["ok"])
        async with Client(front) as c:
            for keys, vals, expected in [(("a", "b"), (43, 55), [0, DENIED]),
                                         (("b", "a"), (56, 44), [DENIED, 0])]:
                result = await c.write_values([c.get_node(ua.NodeId(k, 2)) for k in keys],
                                              [ua.Variant(v, ua.VariantType.Int32) for v in vals], False)
                assert [code.value for code in result] == expected
                d = await rt.request("call", id="front", tool="read_status", expected=0)
                assert d["lastWrite"]["delivery"] == "partially_applied" and d["lastWrite"]["statusCodes"] == expected
            assert [await a.read_value(), await b.read_value()] == [44, 20]
            # Hold the upstream acknowledgement after the device applies the value.
            # A timeout must return a failure on the wire and leave the receipt uncertain.
            written = asyncio.Event()
            release = asyncio.Event()
            calls = []
            attributes = upstream.iserver.attribute_service
            device_write = attributes.write

            async def delayed(params, *args, **kwargs):
                result = await device_write(params, *args, **kwargs)
                if any(row.NodeId == a.nodeid for row in params.NodesToWrite):
                    calls.append(1)
                    written.set()
                    await release.wait()
                return result

            attributes.write = delayed
            try:
                remote = asyncio.create_task(c.write_values([c.get_node(ua.NodeId("a", 2))],
                                                        [ua.Variant(45, ua.VariantType.Int32)], False))
                await asyncio.wait_for(written.wait(), 3)
                pending = await rt.request("call", id="writer", tool="read_status", expected=0)
                assert pending["lastWrite"]["statusCodes"] == []
                result = await asyncio.wait_for(remote, 8)
                assert len(result) == 1 and result[0].is_bad()
                receipt = await rt.request("call", id="front", tool="read_status", expected=0)
                assert receipt["lastWrite"]["delivery"] == "uncertain" and receipt["lastWrite"]["statusCodes"] == []
                release.set()
                await wait_data(rt, "writer", lambda d: d["ok"] and d["channels"][0]["value"] == 45)
                assert calls == [1]
            finally:
                release.set()
                attributes.write = device_write
            print("PASS lost upstream acknowledgement returns a bad wire result, empty codes and no replay", flush=True)
        await rt.request("remove", id="front")
        await rt.request("remove", id="writer")
        print("PASS mapped server relays exact per-item codes in either order", flush=True)


async def server_cases(rt):
    url = endpoint()
    await start(rt, "srv", "server", server_config(url, mappings()))
    await wait_data(rt, "srv", lambda d: d["state"] == "listening")
    async with Client(url) as client:
        session = client.uaclient
        messages = asyncio.Queue()

        async def received(result):
            for data in result.NotificationMessage.NotificationData:
                if hasattr(data, "MonitoredItems"):
                    messages.put_nowait((result.MoreNotifications, data.MonitoredItems))

        async def next_message():
            return await asyncio.wait_for(messages.get(), 5)

        create = ua.CreateSubscriptionParameters(RequestedPublishingInterval=250, RequestedLifetimeCount=120,
                    RequestedMaxKeepAliveCount=2, MaxNotificationsPerPublish=1, PublishingEnabled=True)
        sub_id = (await session.create_subscription(create, received)).SubscriptionId
        items = []
        for handle, key in enumerate(("temperature", "readonly", "enabled"), 1):
            item = ua.MonitoredItemCreateRequest()
            item.ItemToMonitor.NodeId = ua.NodeId(key, 2)
            item.ItemToMonitor.AttributeId = ua.AttributeIds.Value
            item.MonitoringMode = ua.MonitoringMode.Reporting
            item.RequestedParameters.ClientHandle = handle
            item.RequestedParameters.QueueSize = 1
            items.append(item)
        params = ua.CreateMonitoredItemsParameters(SubscriptionId=sub_id,
                    TimestampsToReturn_=ua.TimestampsToReturn.Neither, ItemsToCreate=items)
        created = await session.create_monitored_items(params)
        assert all(r.StatusCode.is_good() and r.RevisedQueueSize == 1 for r in created)
        handles = []
        for expected_more in (True, True, False):
            more, rows = await next_message()
            assert more == expected_more and len(rows) == 1
            assert rows[0].Value.SourceTimestamp is None and rows[0].Value.ServerTimestamp is None
            handles.append(rows[0].ClientHandle)
        assert sorted(handles) == [1, 2, 3]
        print("PASS notification limit, fair drain, MoreNotifications and Neither", flush=True)

        async def publishing(enabled):
            change = ua.SetPublishingModeParameters(PublishingEnabled=enabled, SubscriptionIds=[sub_id])
            assert (await session.set_publishing_mode(change))[0].is_good()

        await publishing(False)
        await session.modify_subscription(ua.ModifySubscriptionParameters(SubscriptionId=sub_id,
                    RequestedPublishingInterval=250, RequestedLifetimeCount=120, RequestedMaxKeepAliveCount=2,
                    MaxNotificationsPerPublish=0))
        for mode, item, result in zip((ua.TimestampsToReturn.Source, ua.TimestampsToReturn.Server,
                                      ua.TimestampsToReturn.Both), items, created):
            change = ua.MonitoredItemModifyRequest(MonitoredItemId=result.MonitoredItemId,
                                                   RequestedParameters=item.RequestedParameters)
            change.RequestedParameters.DiscardOldest = False
            changed = await session.modify_monitored_items(ua.ModifyMonitoredItemsParameters(
                        SubscriptionId=sub_id, TimestampsToReturn_=mode, ItemsToModify=[change]))
            assert changed[0].StatusCode.is_good()
        for value in (22, 27, 22):
            await write(rt, "srv", "opcua_set_values", [("temperature", value)])
            await asyncio.sleep(.55)
        await publishing(True)
        more, rows = await next_message()
        assert not more and len(rows) == 3
        by_handle = {r.ClientHandle: r.Value for r in rows}
        assert by_handle[1].Value.Value == 22
        flags = [(by_handle[i].SourceTimestamp is not None, by_handle[i].ServerTimestamp is not None) for i in (1, 2, 3)]
        assert flags == [(True, False), (False, True), (True, True)], flags
        # The second change returns to the last published value while a different sample is queued.
        await publishing(False)
        for value in (28, 22):
            await write(rt, "srv", "opcua_set_values", [("temperature", value)])
            await asyncio.sleep(.55)
        await publishing(True)
        more, rows = await next_message()
        assert not more and len(rows) == 1 and rows[0].Value.Value.Value == 22
        await session.delete_subscriptions([sub_id])
        print("PASS modified unlimited publish and per-item Source, Server, Both timestamps", flush=True)
        print("PASS paused one-slot queue delivers latest sampled value with DiscardOldest=false", flush=True)

        node = client.get_node(ua.NodeId("temperature", 2))
        wall_ms = lambda: time.time_ns() // 1_000_000
        while not .1 < time.time() % 1 < .35:
            await asyncio.sleep(.015)
        timestamps = []
        for value in (31, 32):
            before = wall_ms()
            await write(rt, "srv", "opcua_set_values", [("temperature", value)])
            after = wall_ms()
            local = await rt.request("call", id="srv", tool="read_status", expected=0)
            stamp = local["lastWrite"]["timestampMs"]
            data = await node.read_data_value()
            assert before <= stamp <= after and data.Value.Value == value
            assert round(data.SourceTimestamp.timestamp() * 1000) == stamp
            timestamps.append(stamp)
            await asyncio.sleep(.035)
        assert timestamps[0] < timestamps[1]
        print("PASS local write and independent read agree on epoch milliseconds", timestamps, flush=True)
    await rt.request("remove", id="srv")


async def run(fixture):
    rt = await Runtime().start(str(fixture.resolve()), None)
    try:
        await client_cases(rt)
        await server_cases(rt)
    finally:
        await rt.close()


if __name__ == "__main__":
    logging.basicConfig(level=logging.CRITICAL)
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture", type=Path, default=Path(__file__).with_name("plugin_runtime_fixture"))
    asyncio.run(run(parser.parse_args().fixture))
