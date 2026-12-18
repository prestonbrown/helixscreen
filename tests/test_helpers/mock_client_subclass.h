// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"

#include <type_traits>

namespace helix::testing {

template <class Client> class ShutdownFirst;

/// Base of every test client that overrides MoonrakerClientMock.
///
/// The mock's restart and simulation threads call this object's virtuals until
/// they are joined, and MoonrakerClientMock joins them in its own destructor,
/// after a subclass's part of the object is gone. A subclass of this class is
/// abstract, so the only way to construct one is ShutdownFirst<Subclass>, whose
/// destructor joins the threads first.
///
/// @code
/// class RecordingClient : public helix::testing::MockClientSubclass { ... };
/// helix::testing::ShutdownFirst<RecordingClient> client;
/// @endcode
class MockClientSubclass : public MoonrakerClientMock {
  public:
    using MoonrakerClientMock::MoonrakerClientMock;

  private:
    template <class> friend class ShutdownFirst;
    /// Implemented only by ShutdownFirst: what keeps a subclass abstract.
    virtual void constructed_through_shutdown_first() = 0;
};

/// The one constructible form of a MockClientSubclass. Its destructor stops the
/// mock's threads before any subclass destructor runs.
template <class Client> class ShutdownFirst final : public Client {
    static_assert(std::is_base_of_v<MockClientSubclass, Client>,
                  "ShutdownFirst wraps a helix::testing::MockClientSubclass");

  public:
    using Client::Client;

    ~ShutdownFirst() override {
        this->impl().shutdown();
    }

  private:
    void constructed_through_shutdown_first() override {}
};

} // namespace helix::testing
