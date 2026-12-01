#pragma once
namespace omega::play {
// 003c8de0: queued script filters run in single player and on the session
// host. A false result leaves native delivery to the caller. This is not
// the rule for every immediate or explicitly addressed network message.
template<class Network, class Filter>
bool filter_queued_message(Network* network, Filter&& filter) {
    return (!network || network->host_console()) && filter();
}
// Preserve Filter -> Handle ordering, including joiners which bypass Filter.
template<class Network, class Filter, class Native>
bool deliver_queued_message(Network* network, Filter&& filter, Native&& native) {
    const bool handled=filter_queued_message(network,filter);
    if(!handled)native();
    return handled;
}
}
