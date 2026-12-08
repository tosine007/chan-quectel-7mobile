/*
   7mobile: the Asterisk Manager Interface actions the 7mobile agent uses (gateway/agent/ami.go in 7mobile-c2c):

     QuectelShowDevices   one QuectelDeviceEntry event per device, then QuectelShowDevicesComplete; the fields are
                          named as chan_dongle's DongleDeviceEntry (IMEIState, IMSIState, ICCIDState, SIMState, ...)
     QuectelReset         AT+CFUN=1,1: the modem restarts, and its SIM asks for its PIN again
     QuectelRestart       the device closed and opened again (When: now | gracefully | when convenient)
     QuectelStop          the device stopped (When: ...)
     QuectelStart         the device started (a stopped device, once a person has seen to its SIM)

   Never a PIN: it goes only over the agent's Unix socket (sim_lock.c).
*/
#include "ast_config.h"

#include <asterisk/manager.h>
#include <asterisk/strings.h>

#include "manager.h"

#include "chan_quectel.h"
#include "error.h"
#include "helpers.h"
#include "sim_lock.h"

static void device_entry(struct mansession* s, const char* id, struct pvt* pvt)
{
    RAII_VAR(struct ast_str*, state_str, pvt_str_state_ex(pvt), ast_free);
    RAII_VAR(struct ast_str*, rssi_str, rssi2dBm(pvt->rssi), ast_free);

    astman_append(s, "Event: QuectelDeviceEntry\r\n");
    if (!ast_strlen_zero(id)) {
        astman_append(s, "ActionID: %s\r\n", id);
    }
    astman_append(s, "Device: %s\r\n", PVT_ID(pvt));
    /* settings */
    astman_append(s, "DataSetting: %s\r\n", CONF_UNIQ(pvt, data_tty));
    if (CONF_UNIQ(pvt, uac) > TRIBOOL_FALSE) {
        astman_append(s, "AudioSetting: %s\r\n", CONF_UNIQ(pvt, alsadev));
    } else {
        astman_append(s, "AudioSetting: %s\r\n", CONF_UNIQ(pvt, audio_tty));
    }
    astman_append(s, "Group: %d\r\n", CONF_SHARED(pvt, group));
    astman_append(s, "Context: %s\r\n", CONF_SHARED(pvt, context));
    astman_append(s, "RequireSimLock: %s\r\n", AST_YESNO(CONF_SHARED(pvt, require_sim_lock)));
    /* state */
    astman_append(s, "State: %s\r\n", ast_str_buffer(state_str));
    astman_append(s, "Voice: %s\r\n", AST_YESNO(pvt->has_voice));
    astman_append(s, "SMS: %s\r\n", AST_YESNO(pvt->has_sms));
    astman_append(s, "Manufacturer: %s\r\n", S_OR(pvt->manufacturer, ""));
    astman_append(s, "Model: %s\r\n", S_OR(pvt->model, ""));
    astman_append(s, "Firmware: %s\r\n", S_OR(pvt->firmware, ""));
    astman_append(s, "IMEIState: %s\r\n", S_OR(pvt->imei, ""));
    astman_append(s, "IMSIState: %s\r\n", S_OR(pvt->imsi, ""));
    astman_append(s, "ICCIDState: %s\r\n", S_OR(pvt->iccid, ""));
    astman_append(s, "SIMState: %s\r\n", sim_state_str(pvt));
    astman_append(s, "GSMRegistrationStatus: %s\r\n", gsm_regstate2str(pvt->gsm_reg_status));
    astman_append(s, "RSSI: %d, %s\r\n", pvt->rssi, ast_str_buffer(rssi_str));
    astman_append(s, "AccessTechnology: %s\r\n", sys_act2str(pvt->act));
    astman_append(s, "ProviderName: %s\r\n", S_OR(pvt->provider_name, ""));
    astman_append(s, "NetworkName: %s\r\n", S_OR(pvt->network_name, ""));
    astman_append(s, "Band: %s\r\n", S_OR(pvt->band, ""));
    astman_append(s, "LocationAreaCode: %s\r\n", S_OR(pvt->location_area_code, ""));
    astman_append(s, "CellID: %s\r\n", S_OR(pvt->cell_id, ""));
    astman_append(s, "SubscriberNumber: %s\r\n", S_OR(pvt->subscriber_number, ""));
    astman_append(s, "TasksInQueue: %u\r\n", (unsigned)PVT_STATE(pvt, at_tasks));
    astman_append(s, "CommandsInQueue: %u\r\n", (unsigned)PVT_STATE(pvt, at_cmds));
    astman_append(s, "CurrentDeviceState: %s\r\n", dev_state2str(pvt->current_state));
    astman_append(s, "DesiredDeviceState: %s\r\n", dev_state2str(pvt->desired_state));
    astman_append(s, "CallsChannels: %u\r\n", (unsigned)PVT_STATE(pvt, chansno));
    astman_append(s, "\r\n");
}

static int manager_show_devices(struct mansession* s, const struct message* m)
{
    const char* const id     = astman_get_header(m, "ActionID");
    const char* const device = astman_get_header(m, "Device");
    size_t count             = 0;
    struct pvt* pvt;

    astman_send_listack(s, m, "Device status list will follow", "start");

    struct ao2_iterator i = ao2_iterator_init(gpublic->pvts, 0);
    while ((pvt = ao2_iterator_next(&i))) {
        /* a device busy for a moment is waited for, not skipped: the agent's report must name every modem */
        ao2_lock(pvt);
        if (ast_strlen_zero(device) || !strcmp(device, PVT_ID(pvt))) {
            device_entry(s, id, pvt);
            count++;
        }
        AO2_UNLOCK_AND_UNREF(pvt);
    }
    ao2_iterator_destroy(&i);

    astman_append(s, "Event: QuectelShowDevicesComplete\r\n");
    if (!ast_strlen_zero(id)) {
        astman_append(s, "ActionID: %s\r\n", id);
    }
    astman_append(s, "EventList: Complete\r\nListItems: %zu\r\n\r\n", count);
    return 0;
}

static int manager_reset(struct mansession* s, const struct message* m)
{
    const char* const device = astman_get_header(m, "Device");
    char buf[256];

    if (ast_strlen_zero(device)) {
        astman_send_error(s, m, "Device not specified");
        return 0;
    }

    const int res = send_reset(device);
    snprintf(buf, sizeof(buf), "[%s] %s", device, res < 0 ? error2str(chan_quectel_err) : "Reset command queued for execute");
    (res ? astman_send_error : astman_send_ack)(s, m, buf);
    return 0;
}

static const char* const when_choices[] = {"now", "gracefully", "when convenient"};

static int manager_restart_action(struct mansession* s, const struct message* m, dev_state_t event)
{
    const char* const device = astman_get_header(m, "Device");
    const char* const when   = astman_get_header(m, "When");
    char buf[256];

    if (ast_strlen_zero(device)) {
        astman_send_error(s, m, "Device not specified");
        return 0;
    }

    for (unsigned i = 0; i < ARRAY_LEN(when_choices); i++) {
        if (event == DEV_STATE_STARTED || (ast_strlen_zero(when) && i == RESTATE_TIME_NOW) || !strcasecmp(when, when_choices[i])) {
            const int res = schedule_restart_event(event, event == DEV_STATE_STARTED ? RESTATE_TIME_NOW : (restate_time_t)i, device);
            snprintf(buf, sizeof(buf), "[%s] %s", device, res < 0 ? error2str(chan_quectel_err) : dev_state2str_msg(event));
            (res ? astman_send_error : astman_send_ack)(s, m, buf);
            return 0;
        }
    }

    astman_send_error(s, m, "Invalid value of When");
    return 0;
}

static int manager_restart(struct mansession* s, const struct message* m) { return manager_restart_action(s, m, DEV_STATE_RESTARTED); }

static int manager_stop(struct mansession* s, const struct message* m) { return manager_restart_action(s, m, DEV_STATE_STOPPED); }

static int manager_start(struct mansession* s, const struct message* m) { return manager_restart_action(s, m, DEV_STATE_STARTED); }

static const struct {
    int (*func)(struct mansession* s, const struct message* m);
    int authority;
    const char* name;
    const char* brief;
    const char* desc;
} actions[] = {
    {manager_show_devices, EVENT_FLAG_SYSTEM | EVENT_FLAG_REPORTING, "QuectelShowDevices", "List Quectel devices",
     "Description: One QuectelDeviceEntry event per device, then QuectelShowDevicesComplete.\n"
     "Variables:\n"
     "	ActionID: <id>		Action ID for this transaction. Will be returned.\n"
     "	Device:   <device>	Only this device.\n"},
    {manager_reset, EVENT_FLAG_SYSTEM | EVENT_FLAG_CONFIG, "QuectelReset", "Reset a Quectel module",
     "Description: Restarts the module (AT+CFUN=1,1); its SIM asks for its PIN again.\n"
     "Variables: (Names marked with * are required)\n"
     "	ActionID: <id>		Action ID for this transaction. Will be returned.\n"
     "	*Device:  <device>	The device to reset.\n"},
    {manager_restart, EVENT_FLAG_SYSTEM | EVENT_FLAG_CONFIG, "QuectelRestart", "Restart a Quectel device",
     "Description: Closes the device and opens it again.\n"
     "Variables: (Names marked with * are required)\n"
     "	ActionID: <id>		Action ID for this transaction. Will be returned.\n"
     "	*Device:  <device>	The device to restart.\n"
     "	When:     < now | gracefully | when convenient > (now when not given)\n"},
    {manager_stop, EVENT_FLAG_SYSTEM | EVENT_FLAG_CONFIG, "QuectelStop", "Stop a Quectel device",
     "Description: Stops the device.\n"
     "Variables: (Names marked with * are required)\n"
     "	ActionID: <id>		Action ID for this transaction. Will be returned.\n"
     "	*Device:  <device>	The device to stop.\n"
     "	When:     < now | gracefully | when convenient > (now when not given)\n"},
    {manager_start, EVENT_FLAG_SYSTEM | EVENT_FLAG_CONFIG, "QuectelStart", "Start a Quectel device",
     "Description: Starts the device (a device stopped for its SIM, once a person has seen to it).\n"
     "Variables: (Names marked with * are required)\n"
     "	ActionID: <id>		Action ID for this transaction. Will be returned.\n"
     "	*Device:  <device>	The device to start.\n"},
};

void manager_register()
{
    for (unsigned i = 0; i < ARRAY_LEN(actions); i++) {
        ast_manager_register2(actions[i].name, actions[i].authority, actions[i].func, self_module(), actions[i].brief, actions[i].desc);
    }
}

void manager_unregister()
{
    for (int i = (int)ARRAY_LEN(actions) - 1; i >= 0; i--) {
        ast_manager_unregister((char*)actions[i].name);
    }
}
