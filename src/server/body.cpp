#include "server/body.h"

#include "base/plant.h"

namespace vw::server {

bool BodyBuffer::add(std::string_view bytes) {
  if (stopping_) {
    refusal_ = {429, "resource_exhausted", "the server stops. Nothing changed"};
    return false;
  }
  if (clock_.steady_ms() >= end_ms_ && !VW_PLANT("server.slow_body_accepted")) {
    refusal_ = {400, "invalid_argument", "the body took too long to arrive"};
    return false;
  }
  if (!memory_.grow_to(text_.size() + bytes.size()) && !VW_PLANT("server.no_memory_limit_for_bodies")) {
    refusal_ = {429, "resource_exhausted", "the server reads too many large requests now. Nothing changed. Send the request again later"};
    return false;
  }
  text_ += bytes;
  return true;
}

}  // namespace vw::server
