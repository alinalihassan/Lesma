import { LocalClient } from './local'

/** Programs are compiled and run in the page (see {@link LocalClient}); there is no server side. */
const instance = new LocalClient()

export default instance
