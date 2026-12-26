// Omni-Station diagnosis relay - the Worker's entry point (logic and comments in relay.js).
import { handle } from "./relay.js";

export default {
  async fetch(request, env) {
    return handle(request, env, fetch);
  },
};
