// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CHROME_BROWSER_NET_ALLOY_PROFILE_BLOCK_EVENTS_H_
#define CHROME_BROWSER_NET_ALLOY_PROFILE_BLOCK_EVENTS_H_

#include <utility>

#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/unguessable_token.h"
#include "content/public/browser/network_service_instance.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "services/network/public/mojom/network_service.mojom.h"

namespace alloy {

// Owned on browser UI by the profile's network service. One observer source
// covers every partition of this profile, without including system traffic.
class AlloyProfileBlockEvents
    : public network::mojom::AlloyGuardBlockEventObserver {
 public:
  using Observer = base::RepeatingCallback<void(
      network::mojom::AlloyGuardBlockEventPtr, base::OnceClosure)>;

  void Observe(Observer observer) {
    receiver_.reset();
    delivery_lifetime_.InvalidateWeakPtrs();
    delivering_ = false;
    observer_ = std::move(observer);
    if (observer_)
      Bind();
  }

  void Configure(network::mojom::NetworkContextParams& params) const {
    params.alloy_block_event_source = source_;
  }

 private:
  void Bind() {
    content::GetNetworkService()->SetAlloyBlockEventObserver(
        source_, receiver_.BindNewPipeAndPassRemote());
    receiver_.set_disconnect_handler(base::BindOnce(
        &AlloyProfileBlockEvents::Reconnect, base::Unretained(this)));
  }

  void Reconnect() {
    receiver_.reset();
    // A restarted service must not hand the guest a second event while the
    // old process's last delivery is still awaiting the guest callback.
    if (observer_ && !delivering_)
      Bind();
  }

  void OnConsumed(OnBlockEventCallback consumed) {
    delivering_ = false;
    if (!receiver_.is_bound())
      Bind();
    else
      std::move(consumed).Run();
  }

  void OnBlockEvent(network::mojom::AlloyGuardBlockEventPtr event,
                    OnBlockEventCallback consumed) override {
    // An embedder may clear the observer or release its context reentrantly.
    auto observer = observer_;
    if (observer) {
      delivering_ = true;
      observer.Run(std::move(event),
                   base::BindOnce(&AlloyProfileBlockEvents::OnConsumed,
                                  delivery_lifetime_.GetWeakPtr(),
                                  std::move(consumed)));
    }
  }

  const base::UnguessableToken source_ = base::UnguessableToken::Create();
  Observer observer_;
  bool delivering_ = false;
  mojo::Receiver<network::mojom::AlloyGuardBlockEventObserver> receiver_{this};
  base::WeakPtrFactory<AlloyProfileBlockEvents> delivery_lifetime_{this};
};

}  // namespace alloy
#endif  // CHROME_BROWSER_NET_ALLOY_PROFILE_BLOCK_EVENTS_H_
