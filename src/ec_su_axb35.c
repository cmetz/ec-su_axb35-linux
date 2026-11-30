// ec_su_axb35.c

#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/hwmon-sysfs.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>

extern int ec_read(u8 addr, u8 *val);
extern int ec_write(u8 addr, u8 val);

enum fan_mode { AUTO, FIXED, CURVE };

struct ec_fan {
    const char    *name;
    u8             speed_reg_high;
    u8             speed_reg_low;
    u8             mode_reg;
    u8             duty_reg; /* duty override: 0x80 | percent; 0x00 = the firmware's own control; 0 = none */
    u8             rampup_curve[6];
    u8             rampdown_curve[6];
    enum fan_mode  mode;
    struct device *dev;
};

struct ec_temp {
    const char    *name;
    u8             reg;
    u8             temp_min;
    u8             temp_max;
    struct device *dev;
};

struct ec_apu {
    const char    *name;
    u8             power_mode_reg;
    struct device *dev;
};

static struct class *ec_class;

static struct ec_fan ec_fans[] = {
    { .name           = "fan1",
      .speed_reg_high = 0x35,
      .speed_reg_low  = 0x36,
      .duty_reg       = 0x33,
      .mode_reg       = 0x21,
      .rampup_curve   = { 0, 60, 70, 83, 95, 97 },
      .rampdown_curve = { 0, 40, 50, 80, 94, 96 } },
    { .name           = "fan2",
      .speed_reg_high = 0x37,
      .speed_reg_low  = 0x38,
      .duty_reg       = 0x34,
      .mode_reg       = 0x23,
      .rampup_curve   = { 0, 60, 70, 83, 95, 97 },
      .rampdown_curve = { 0, 40, 50, 80, 94, 96 } },
    { .name           = "fan3",
      .speed_reg_high = 0x28,
      .speed_reg_low  = 0x29,
      .mode_reg       = 0x25,
      .rampup_curve   = { 0, 20, 60, 83, 95, 97 },
      .rampdown_curve = { 0, 0, 50, 80, 94, 96 } },
};

static struct ec_temp ec_temp = {
    .name = "temp1",
    .reg  = 0x70,
};

static struct ec_apu ec_apu = {
    .name           = "apu",
    .power_mode_reg = 0x31,
};

/*
 * The duty override of fan1 and fan2. On some EC firmware (seen with BIOS 3.11) writes to the mode and level registers
 * no longer move the fans, while this override does: 0x80 | percent takes the fan over, 0x00 hands it back to the
 * firmware. Found in the board's DSDT by nathanmarlor/strix-halo-fan-control.
 */
static ssize_t fan_duty_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    u8             val;

    if (ec_read(fan->duty_reg, &val))
        return -EIO;
    if (!(val & 0x80))
        return sprintf(buf, "auto\n");
    return sprintf(buf, "%u\n", val & 0x7f);
}

/*
 * Driver-held duty for fan1 and fan2, also exposed through hwmon (pwmX, pwmX_enable and
 * pwmX_auto_pointN_*). The EC takes a held fan back after a while without changing the
 * duty register, so the update worker writes the held duty again every second.
 *
 * pwmX_enable: 0 = full (max_duty), 1 = manual (pwmX), 2 = the firmware's own control
 * (the default at load), 3 = the driver's curve on the EC temperature: pwmX_auto_point1..5
 * _temp/_pwm, linear between points. Below point 1 the fan stays with the firmware, which
 * may stop it; the driver takes it over at point 1 and hands it back
 * pwmX_auto_point1_temp_hyst below it. Rising duty applies at once, falling duty by at
 * most FAN_CURVE_STEP % per second. A stopped fan may not start at a low duty (on a
 * Bosgame M5 one of two stayed at 0 rpm at 30 %), so a takeover starts at FAN_START_PCT %
 * or more. A curve whose temperatures don't rise point by point holds max_duty.
 */
#define FAN_DUTY_MANUAL  0x80
#define FAN_CURVE_POINTS 5
#define FAN_CURVE_STEP   1
#define FAN_START_PCT    50

enum fan_pwm_mode { PWM_FULL = 0, PWM_MANUAL = 1, PWM_FIRMWARE = 2, PWM_CURVE = 3 };

static unsigned int max_duty = 100;
module_param(max_duty, uint, 0444);
MODULE_PARM_DESC(max_duty, "Highest duty in % the driver sets (1-100, default 100). "
                           "On a Bosgame M5 one CPU fan can't hold 100% when hot; 80 keeps both at full rpm");

struct fan_ctl {
    enum fan_pwm_mode mode;
    u8                held;   /* duty held now in %, 0 = the firmware's control */
    u8                manual; /* duty for PWM_MANUAL in % */
    u8                temp[FAN_CURVE_POINTS]; /* °C */
    u8                pct[FAN_CURVE_POINTS];
    u8                hyst; /* °C */
};

/* fan_ctls[i] drives ec_fans[i]; only fan1 and fan2 have a duty register. */
static struct fan_ctl fan_ctls[2] = {
    [0 ... 1] = { .mode   = PWM_FIRMWARE,
                  .manual = 100,
                  .temp   = { 50, 60, 70, 75, 85 },
                  .pct    = { 30, 45, 65, 80, 100 },
                  .hyst   = 5 },
};
static DEFINE_MUTEX(fan_ctl_lock);

static u8 fan_cap(unsigned int pct)
{
    return min_t(unsigned int, pct, max_duty);
}

/* Hold pct on fan i, or hand it back to the firmware with 0. Call with fan_ctl_lock held. */
static int fan_ctl_hold(int i, u8 pct)
{
    fan_ctls[i].held = pct;
    return ec_write(ec_fans[i].duty_reg, pct ? FAN_DUTY_MANUAL | pct : 0x00);
}

static int fan_ctl_set_mode(int i, enum fan_pwm_mode mode)
{
    int ret = 0;

    mutex_lock(&fan_ctl_lock);
    fan_ctls[i].mode = mode;
    switch (mode) {
    case PWM_FULL:
        ret = fan_ctl_hold(i, fan_cap(100));
        break;
    case PWM_MANUAL:
        ret = fan_ctl_hold(i, fan_cap(fan_ctls[i].manual));
        break;
    case PWM_FIRMWARE:
        ret = fan_ctl_hold(i, 0);
        break;
    case PWM_CURVE: /* the worker applies it within a second */
        break;
    }
    mutex_unlock(&fan_ctl_lock);
    return ret;
}

/* Duty the curve asks for at temp; 0 = leave the fan with (or hand it back to) the firmware. */
static u8 fan_curve_pct(const struct fan_ctl *c, u8 temp)
{
    int i;

    for (i = 1; i < FAN_CURVE_POINTS; i++)
        if (c->temp[i] <= c->temp[i - 1])
            return 100;
    if (temp < c->temp[0])
        return (c->held && temp + c->hyst > c->temp[0]) ? c->pct[0] : 0;
    for (i = 1; i < FAN_CURVE_POINTS; i++)
        if (temp < c->temp[i])
            return c->pct[i - 1] + (c->pct[i] - c->pct[i - 1]) * (temp - c->temp[i - 1]) /
                                       (c->temp[i] - c->temp[i - 1]);
    return c->pct[FAN_CURVE_POINTS - 1];
}

/* Called by the update worker every second. */
static void fan_ctl_update(u8 temp, bool temp_ok)
{
    int i;

    mutex_lock(&fan_ctl_lock);
    for (i = 0; i < ARRAY_SIZE(fan_ctls); i++) {
        struct fan_ctl *c      = &fan_ctls[i];
        u8              target = 0;

        switch (c->mode) {
        case PWM_FULL:
            target = fan_cap(100);
            break;
        case PWM_MANUAL:
            target = fan_cap(c->manual);
            break;
        case PWM_FIRMWARE:
            break;
        case PWM_CURVE:
            if (!temp_ok) {
                target = c->held; /* keep what we have; the firmware keeps a fan it has */
                break;
            }
            target = fan_cap(fan_curve_pct(c, temp));
            if (target && !c->held)
                target = max(target, fan_cap(FAN_START_PCT));
            else if (target && target + FAN_CURVE_STEP < c->held)
                target = c->held - FAN_CURVE_STEP;
            break;
        }
        if (target || c->held)
            fan_ctl_hold(i, target);
    }
    mutex_unlock(&fan_ctl_lock);
}

static ssize_t fan_duty_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    int            i   = fan - ec_fans;
    u8             pct;

    if (sysfs_streq(buf, "auto"))
        return fan_ctl_set_mode(i, PWM_FIRMWARE) ? -EIO : count;
    /* 1-100: a held 0 % would stop the fan, and 0 means "the firmware's" to the worker */
    if (kstrtou8(buf, 10, &pct) || pct < 1 || pct > 100)
        return -EINVAL;
    mutex_lock(&fan_ctl_lock);
    fan_ctls[i].manual = pct;
    mutex_unlock(&fan_ctl_lock);
    return fan_ctl_set_mode(i, PWM_MANUAL) ? -EIO : count;
}

static struct device_attribute dev_attr_fan_duty = __ATTR(duty, 0644, fan_duty_show, fan_duty_store);

static u16 fan_read_rpm(struct ec_fan *fan);

static ssize_t fan_rpm_show(struct device *dev, struct device_attribute *attr,
                            char *buf)
{
    return sprintf(buf, "%u\n", fan_read_rpm(dev_get_drvdata(dev)));
}

static u16 fan_read_rpm(struct ec_fan *fan)
{
    u8             hi;
    // TODO: handle error
    ec_read(fan->speed_reg_high, &hi);
    u8 lo;
    // TODO: handle error
    ec_read(fan->speed_reg_low, &lo);
    u16 rpm = (hi << 8) | lo;
    // wired fan3 behavior, displaying 8000 before turning to 0
    if (strcmp(fan->name, "fan3") == 0 && rpm == 8000)
        rpm = 0;
    return rpm;
}

static struct device_attribute dev_attr_fan_rpm =
    __ATTR(rpm, 0444, fan_rpm_show, NULL);

static void update_fan_mode(struct ec_fan *fan)
{
    u8 val;
    // TODO: handle error
    ec_read(fan->mode_reg, &val);

    switch (val) {
    case 0x10:
    case 0x20:
    case 0x30:
        fan->mode = AUTO;
        break;
    case 0x11:
    case 0x21:
    case 0x31:
        // curve and fixed use the value in the EC register
        // so fixed is only allowed if it was already know as
        // FIXED to the driver
        if (fan->mode != FIXED) {
            fan->mode = CURVE;
        } else {
            fan->mode = FIXED;
        }
        break;
    }
}

static ssize_t fan_mode_show(struct device *dev, struct device_attribute *attr,
                             char *buf)
{
    struct ec_fan *fan = dev_get_drvdata(dev);

    update_fan_mode(fan);

    const char *mode = "unknown";
    switch (fan->mode) {
    case AUTO:
        mode = "auto";
        break;
    case FIXED:
        mode = "fixed";
        break;
    case CURVE:
        mode = "curve";
        break;
    }

    return sprintf(buf, "%s\n", mode);
}

static u8 read_fan_level(struct ec_fan *fan)
{
    u8 val;
    // TODO: handle error
    ec_read(fan->mode_reg + 1, &val);

    switch (val & 0xF) {
    case 0x2: // 20%
        return 1;
    case 0x3: // 40%
        return 2;
    case 0x4: // 60%
        return 3;
    case 0x5: // 80%
        return 4;
    case 0x6: // 100%
        return 5;
    case 0x7:
    default: // off
        return 0;
    }
}

static ssize_t fan_level_show(struct device *dev, struct device_attribute *attr,
                              char *buf)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    return sprintf(buf, "%u\n", read_fan_level(fan));
}

static void write_fan_level(struct ec_fan *fan, u8 level)
{
    u8 val;

    switch (fan->mode_reg) {
    case 0x21:
        val = 0x10;
        break;
    case 0x23:
        val = 0x20;
        break;
    case 0x25:
        val = 0x30;
        break;
    }

    switch (level) {
    case 0:
        val += 0x7;
        break;
    case 1:
        val += 0x2;
        break;
    case 2:
        val += 0x3;
        break;
    case 3:
        val += 0x4;
        break;
    case 4:
        val += 0x5;
        break;
    case 5:
    default:
        val += 0x6;
    }

    // TODO: handle error
    ec_write(fan->mode_reg + 1, val);
}

static ssize_t fan_level_store(struct device           *dev,
                               struct device_attribute *attr, const char *buf,
                               size_t count)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    u8             val;

    if (kstrtou8(buf, 10, &val))
        return -EINVAL;

    write_fan_level(fan, val);

    return count;
}

static struct device_attribute dev_attr_fan_level =
    __ATTR(level, 0644, fan_level_show, fan_level_store);

static ssize_t fan_mode_store(struct device *dev, struct device_attribute *attr,
                              const char *buf, size_t count)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    u8             val;

    if (sysfs_streq(buf, "auto")) {
        fan->mode = AUTO;
    } else if (sysfs_streq(buf, "fixed")) {
        fan->mode = FIXED;
    } else if (sysfs_streq(buf, "curve")) {
        fan->mode = CURVE;
    } else {
        return -EINVAL;
    }

    switch (fan->mode) {
    case AUTO:
        fan->mode = AUTO;
        switch (fan->mode_reg) {
        case 0x21:
            val = 0x10;
            break;
        case 0x23:
            val = 0x20;
            break;
        case 0x25:
            val = 0x30;
            break;
        default:
            return -EINVAL;
        }
        break;
    case FIXED:
    case CURVE:
        switch (fan->mode_reg) {
        case 0x21:
            val = 0x11;
            break;
        case 0x23:
            val = 0x21;
            break;
        case 0x25:
            val = 0x31;
            break;
        default:
            return -EINVAL;
        }
        break;
    }

    // TODO: handle error
    ec_write(fan->mode_reg, val);

    // When switching to CURVE mode, set initial fan level based on current temperature
    // to prevent RPM burst from inappropriate starting level
    if (fan->mode == CURVE) {
        u8 temp;
        // TODO: handle error
        if (ec_read(ec_temp.reg, &temp) == 0) {
            u8 initial_level = 0;
            int i;
            
            // Find the appropriate level based on current temperature
            // Use rampup curve for initial positioning to be more responsive
            for (i = 5; i > 0; i--) {
                if (temp >= fan->rampup_curve[i]) {
                    initial_level = i;
                    break;
                }
            }
            
            write_fan_level(fan, initial_level);
        }
    }

    return count;
}

static struct device_attribute dev_attr_fan_mode =
    __ATTR(mode, 0644, fan_mode_show, fan_mode_store);

static ssize_t fan_curve_show(u8 *curve, char *buf)
{
    int   i;
    char *p = buf;

    for (i = 1; i < 6; i++) {
        p += sprintf(p, "%d", curve[i]);
        if (i < 5) {
            *p++ = ',';
        }
    }
    *p++ = '\n';
    *p   = '\0';

    return p - buf;
}

static ssize_t fan_curve_store(u8 *curve, const char *buf, size_t count)
{
    char *str = kstrndup(buf, count, GFP_KERNEL);
    char *token;
    int   values[5];
    int   i   = 0;
    int   ret = 0;

    if (!str)
        return -ENOMEM;

    token = strsep(&str, ",");
    while (token && i < 5) {
        if (kstrtoint(token, 10, &values[i]) < 0) {
            ret = -EINVAL;
            break;
        }
        if (values[i] < 0 || values[i] > 100) {
            ret = -EINVAL;
            break;
        }
        i++;
        token = strsep(&str, ",");
    }

    if (i != 5)
        ret = -EINVAL;

    if (ret == 0) {
        for (i = 0; i < 5; i++) {
            curve[i + 1] = values[i];
        }
    }

    kfree(str);
    return ret ? ret : count;
}

static ssize_t fan_rampup_curve_show(struct device           *dev,
                                     struct device_attribute *attr, char *buf)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    return fan_curve_show(fan->rampup_curve, buf);
}

static ssize_t fan_rampup_curve_store(struct device           *dev,
                                      struct device_attribute *attr,
                                      const char *buf, size_t count)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    return fan_curve_store(fan->rampup_curve, buf, count);
}

static struct device_attribute dev_attr_fan_rampup_curve =
    __ATTR(rampup_curve, 0644, fan_rampup_curve_show, fan_rampup_curve_store);

static ssize_t fan_rampdown_curve_show(struct device           *dev,
                                       struct device_attribute *attr, char *buf)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    return fan_curve_show(fan->rampdown_curve, buf);
}

static ssize_t fan_rampdown_curve_store(struct device           *dev,
                                        struct device_attribute *attr,
                                        const char *buf, size_t count)
{
    struct ec_fan *fan = dev_get_drvdata(dev);
    return fan_curve_store(fan->rampdown_curve, buf, count);
}

static struct device_attribute dev_attr_fan_rampdown_curve = __ATTR(
    rampdown_curve, 0644, fan_rampdown_curve_show, fan_rampdown_curve_store);

static ssize_t temp_current_show(struct device           *dev,
                                 struct device_attribute *attr, char *buf)
{
    struct ec_temp *temp = dev_get_drvdata(dev);
    u8              val;
    // TODO: handle error
    ec_read(temp->reg, &val);
    return sprintf(buf, "%u\n", val);
}

static struct device_attribute dev_attr_temp_cur =
    __ATTR(temp, 0444, temp_current_show, NULL);

static ssize_t temp_min_show(struct device *dev, struct device_attribute *attr,
                             char *buf)
{
    struct ec_temp *temp = dev_get_drvdata(dev);
    return sprintf(buf, "%u\n", temp->temp_min);
}

static struct device_attribute dev_attr_temp_min =
    __ATTR(min, 0444, temp_min_show, NULL);

static ssize_t temp_max_show(struct device *dev, struct device_attribute *attr,
                             char *buf)
{
    struct ec_temp *temp = dev_get_drvdata(dev);
    return sprintf(buf, "%u\n", temp->temp_max);
}

static struct device_attribute dev_attr_temp_max =
    __ATTR(max, 0444, temp_max_show, NULL);

static ssize_t apu_power_mode_show(struct device           *dev,
                                   struct device_attribute *attr, char *buf)
{
    struct ec_apu *apu = dev_get_drvdata(dev);
    u8             val;
    // TODO: handle error
    ec_read(apu->power_mode_reg, &val);

    const char *mode = "unknown";
    switch (val) {
    case 0x00:
        mode = "balanced";
        break;
    case 0x01:
        mode = "performance";
        break;
    case 0x02:
        mode = "quiet";
        break;
    default:
        return -EINVAL;
    }

    return sprintf(buf, "%s\n", mode);
}

static ssize_t apu_power_mode_store(struct device           *dev,
                                    struct device_attribute *attr,
                                    const char *buf, size_t count)
{
    struct ec_apu *apu = dev_get_drvdata(dev);
    u8             val;
    if (sysfs_streq(buf, "balanced")) {
        val = 0x00;
    } else if (sysfs_streq(buf, "performance")) {
        val = 0x01;
    } else if (sysfs_streq(buf, "quiet")) {
        val = 0x02;
    } else {
        return -EINVAL;
    }

    ec_write(apu->power_mode_reg, val);
    return count;
}

static struct device_attribute dev_attr_apu_power_mode =
    __ATTR(power_mode, 0644, apu_power_mode_show, apu_power_mode_store);

static struct delayed_work ec_update_work;

static void ec_update_worker(struct work_struct *work)
{
    u8   temp    = 0;
    bool temp_ok = ec_read(ec_temp.reg, &temp) == 0;
    int  i;

    // Update min/max
    if (ec_temp.temp_min == 0 || temp < ec_temp.temp_min)
        ec_temp.temp_min = temp;

    if (temp > ec_temp.temp_max)
        ec_temp.temp_max = temp;

    // update fan level if curve mode is active
    for (i = 0; i < ARRAY_SIZE(ec_fans); i++) {
        struct ec_fan *fan = &ec_fans[i];

        if (fan->mode == CURVE) {
            u8 level = read_fan_level(fan);
            if (level < 5 && temp >= fan->rampup_curve[level + 1]) {
                write_fan_level(fan, level + 1);
            } else if (level > 0 && temp <= fan->rampdown_curve[level])
                write_fan_level(fan, level - 1);
        }
    }

    fan_ctl_update(temp, temp_ok);

    // Requeue the work
    schedule_delayed_work(&ec_update_work,
                          msecs_to_jiffies(1000)); // every 1 sec
}

/* hwmon interface: temp1 (EC), fan1-3, pwm1-2 with pwmX_enable and a 5-point curve */
static struct platform_device *ec_pdev;
static struct device          *ec_hwmon;

static const char *const ec_fan_labels[] = { "CPU fan 1", "CPU fan 2", "System fan" };

static umode_t ec_hwmon_is_visible(const void *data, enum hwmon_sensor_types type, u32 attr, int channel)
{
    switch (type) {
    case hwmon_temp:
    case hwmon_fan:
        return 0444;
    case hwmon_pwm:
        return 0644;
    default:
        return 0;
    }
}

static int ec_hwmon_read(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, long *val)
{
    u8 v;

    switch (type) {
    case hwmon_temp:
        if (ec_read(ec_temp.reg, &v))
            return -EIO;
        *val = v * 1000L;
        return 0;
    case hwmon_fan:
        *val = fan_read_rpm(&ec_fans[channel]);
        return 0;
    case hwmon_pwm:
        mutex_lock(&fan_ctl_lock);
        if (attr == hwmon_pwm_enable)
            *val = fan_ctls[channel].mode;
        else /* 0 while the firmware has the fan: its duty isn't readable */
            *val = DIV_ROUND_CLOSEST(fan_ctls[channel].held * 255, 100);
        mutex_unlock(&fan_ctl_lock);
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

static int ec_hwmon_read_string(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel,
                                const char **str)
{
    if (type == hwmon_temp)
        *str = "EC";
    else if (type == hwmon_fan)
        *str = ec_fan_labels[channel];
    else
        return -EOPNOTSUPP;
    return 0;
}

static int ec_hwmon_write(struct device *dev, enum hwmon_sensor_types type, u32 attr, int channel, long val)
{
    unsigned int pct;

    if (type != hwmon_pwm)
        return -EOPNOTSUPP;
    if (attr == hwmon_pwm_enable) {
        if (val < PWM_FULL || val > PWM_CURVE)
            return -EINVAL;
        return fan_ctl_set_mode(channel, val) ? -EIO : 0;
    }
    /* pwmX: stored as the manual duty, applied when pwmX_enable is 1 */
    if (val < 0 || val > 255)
        return -EINVAL;
    pct = DIV_ROUND_CLOSEST(val * 100, 255);
    if (!pct) /* a held 0 % would stop the fan */
        return -EINVAL;
    mutex_lock(&fan_ctl_lock);
    fan_ctls[channel].manual = pct;
    if (fan_ctls[channel].mode == PWM_MANUAL)
        fan_ctl_hold(channel, fan_cap(pct));
    mutex_unlock(&fan_ctl_lock);
    return 0;
}

static const struct hwmon_ops ec_hwmon_ops = {
    .is_visible  = ec_hwmon_is_visible,
    .read        = ec_hwmon_read,
    .read_string = ec_hwmon_read_string,
    .write       = ec_hwmon_write,
};

static const struct hwmon_channel_info *const ec_hwmon_info[] = {
    HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL),
    HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_LABEL, HWMON_F_INPUT | HWMON_F_LABEL,
                       HWMON_F_INPUT | HWMON_F_LABEL),
    HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE, HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
    NULL
};

static const struct hwmon_chip_info ec_hwmon_chip = {
    .ops  = &ec_hwmon_ops,
    .info = ec_hwmon_info,
};

/* pwmX_auto_pointN_temp (m°C) / _pwm (0-255), pwmX_auto_point1_temp_hyst (m°C) */
static ssize_t curve_temp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sensor_device_attribute_2 *sa = to_sensor_dev_attr_2(attr);

    return sprintf(buf, "%d\n", fan_ctls[sa->nr].temp[sa->index] * 1000);
}

static ssize_t curve_temp_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct sensor_device_attribute_2 *sa = to_sensor_dev_attr_2(attr);
    long                              val;

    if (kstrtol(buf, 10, &val) || val < 0 || val > 105000)
        return -EINVAL;
    mutex_lock(&fan_ctl_lock);
    fan_ctls[sa->nr].temp[sa->index] = DIV_ROUND_CLOSEST(val, 1000);
    mutex_unlock(&fan_ctl_lock);
    return count;
}

static ssize_t curve_pwm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct sensor_device_attribute_2 *sa = to_sensor_dev_attr_2(attr);

    return sprintf(buf, "%d\n", DIV_ROUND_CLOSEST(fan_ctls[sa->nr].pct[sa->index] * 255, 100));
}

static ssize_t curve_pwm_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct sensor_device_attribute_2 *sa = to_sensor_dev_attr_2(attr);
    unsigned long                     val;
    unsigned int                      pct;

    if (kstrtoul(buf, 10, &val) || val > 255)
        return -EINVAL;
    pct = DIV_ROUND_CLOSEST(val * 100, 255);
    if (!pct) /* a held 0 % would stop the fan; start the curve higher instead */
        return -EINVAL;
    mutex_lock(&fan_ctl_lock);
    fan_ctls[sa->nr].pct[sa->index] = pct;
    mutex_unlock(&fan_ctl_lock);
    return count;
}

static ssize_t curve_hyst_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sprintf(buf, "%d\n", fan_ctls[to_sensor_dev_attr(attr)->index].hyst * 1000);
}

static ssize_t curve_hyst_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    long val;

    if (kstrtol(buf, 10, &val) || val < 0 || val > 20000)
        return -EINVAL;
    mutex_lock(&fan_ctl_lock);
    fan_ctls[to_sensor_dev_attr(attr)->index].hyst = DIV_ROUND_CLOSEST(val, 1000);
    mutex_unlock(&fan_ctl_lock);
    return count;
}

#define CURVE_POINT_ATTRS(f, p)                                                         \
    static SENSOR_DEVICE_ATTR_2_RW(pwm##f##_auto_point##p##_temp, curve_temp, f - 1, p - 1); \
    static SENSOR_DEVICE_ATTR_2_RW(pwm##f##_auto_point##p##_pwm, curve_pwm, f - 1, p - 1)

CURVE_POINT_ATTRS(1, 1);
CURVE_POINT_ATTRS(1, 2);
CURVE_POINT_ATTRS(1, 3);
CURVE_POINT_ATTRS(1, 4);
CURVE_POINT_ATTRS(1, 5);
CURVE_POINT_ATTRS(2, 1);
CURVE_POINT_ATTRS(2, 2);
CURVE_POINT_ATTRS(2, 3);
CURVE_POINT_ATTRS(2, 4);
CURVE_POINT_ATTRS(2, 5);
static SENSOR_DEVICE_ATTR_RW(pwm1_auto_point1_temp_hyst, curve_hyst, 0);
static SENSOR_DEVICE_ATTR_RW(pwm2_auto_point1_temp_hyst, curve_hyst, 1);

#define CURVE_POINT_ATTR_PTRS(f, p)                                   \
    &sensor_dev_attr_pwm##f##_auto_point##p##_temp.dev_attr.attr,      \
        &sensor_dev_attr_pwm##f##_auto_point##p##_pwm.dev_attr.attr

static struct attribute *ec_hwmon_curve_attrs[] = {
    CURVE_POINT_ATTR_PTRS(1, 1), CURVE_POINT_ATTR_PTRS(1, 2), CURVE_POINT_ATTR_PTRS(1, 3),
    CURVE_POINT_ATTR_PTRS(1, 4), CURVE_POINT_ATTR_PTRS(1, 5), CURVE_POINT_ATTR_PTRS(2, 1),
    CURVE_POINT_ATTR_PTRS(2, 2), CURVE_POINT_ATTR_PTRS(2, 3), CURVE_POINT_ATTR_PTRS(2, 4),
    CURVE_POINT_ATTR_PTRS(2, 5), &sensor_dev_attr_pwm1_auto_point1_temp_hyst.dev_attr.attr,
    &sensor_dev_attr_pwm2_auto_point1_temp_hyst.dev_attr.attr,
    NULL
};
ATTRIBUTE_GROUPS(ec_hwmon_curve);

static dev_t         ec_su_axb35_dev;
static struct class *ec_class;

static int __init ec_su_axb35_init(void)
{
    int i;
    int ret;

    ret = alloc_chrdev_region(&ec_su_axb35_dev, 0, ARRAY_SIZE(ec_fans) + 2,
                              "ec_su_axb35");
    if (ret < 0) {
        pr_err("ec_su_axb35: Failed to allocation major number\n");
        return ret;
    }

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
    ec_class = class_create("ec_su_axb35");
#else
    ec_class = class_create(THIS_MODULE, "ec_su_axb35");
#endif

    if (IS_ERR(ec_class)) {
        unregister_chrdev_region(ec_su_axb35_dev, ARRAY_SIZE(ec_fans) + 2);
        return PTR_ERR(ec_class);
    }

    for (i = 0; i < ARRAY_SIZE(ec_fans); i++) {
        struct ec_fan *fan = &ec_fans[i];

        fan->dev = device_create(
            ec_class, NULL, MKDEV(MAJOR(ec_su_axb35_dev), i), fan, fan->name);
        if (IS_ERR(fan->dev))
            continue;

        dev_set_drvdata(fan->dev, fan);
        device_create_file(fan->dev, &dev_attr_fan_rpm);
        device_create_file(fan->dev, &dev_attr_fan_mode);
        device_create_file(fan->dev, &dev_attr_fan_level);
        device_create_file(fan->dev, &dev_attr_fan_rampup_curve);
        device_create_file(fan->dev, &dev_attr_fan_rampdown_curve);
        if (fan->duty_reg)
            device_create_file(fan->dev, &dev_attr_fan_duty);
        update_fan_mode(fan);
    }

    ec_temp.dev = device_create(
        ec_class, NULL, MKDEV(MAJOR(ec_su_axb35_dev), ARRAY_SIZE(ec_fans)),
        &ec_temp, ec_temp.name);
    if (!IS_ERR(ec_temp.dev)) {
        dev_set_drvdata(ec_temp.dev, &ec_temp);
        device_create_file(ec_temp.dev, &dev_attr_temp_cur);
        device_create_file(ec_temp.dev, &dev_attr_temp_min);
        device_create_file(ec_temp.dev, &dev_attr_temp_max);
    }

    ec_apu.dev = device_create(
        ec_class, NULL, MKDEV(MAJOR(ec_su_axb35_dev), ARRAY_SIZE(ec_fans) + 1),
        &ec_apu, ec_apu.name);
    if (!IS_ERR(ec_apu.dev)) {
        dev_set_drvdata(ec_apu.dev, &ec_apu);
        device_create_file(ec_apu.dev, &dev_attr_apu_power_mode);
    }

    if (max_duty < 1 || max_duty > 100) {
        pr_warn("ec_su_axb35: max_duty %u out of range, using 100\n", max_duty);
        max_duty = 100;
    }
    ec_pdev = platform_device_register_simple("ec_su_axb35", PLATFORM_DEVID_NONE, NULL, 0);
    if (IS_ERR(ec_pdev)) {
        pr_warn("ec_su_axb35: no platform device, so no hwmon interface\n");
        ec_pdev = NULL;
    } else {
        ec_hwmon = hwmon_device_register_with_info(&ec_pdev->dev, "ec_su_axb35", NULL, &ec_hwmon_chip,
                                                   ec_hwmon_curve_groups);
        if (IS_ERR(ec_hwmon)) {
            pr_warn("ec_su_axb35: hwmon registration failed (%ld)\n", PTR_ERR(ec_hwmon));
            ec_hwmon = NULL;
        }
    }

    INIT_DELAYED_WORK(&ec_update_work, ec_update_worker);
    schedule_delayed_work(&ec_update_work, msecs_to_jiffies(1000));

    pr_info("ec_su_axb35: Sixunited AXB35-02 EC driver loaded\n");
    return 0;
}

static void __exit ec_su_axb35_exit(void)
{
    int i;

    /* Stop the worker first, so it can't write a held duty back after the hand-back below */
    cancel_delayed_work_sync(&ec_update_work);
    if (ec_hwmon)
        hwmon_device_unregister(ec_hwmon);
    if (ec_pdev)
        platform_device_unregister(ec_pdev);

    /* Reset all fans to AUTO mode before unloading */
    for (i = 0; i < ARRAY_SIZE(ec_fans); i++) {
        struct ec_fan *fan = &ec_fans[i];
        u8 val;

        fan->mode = AUTO;
        if (fan->duty_reg)
            ec_write(fan->duty_reg, 0x00); /* hand a duty override back to the firmware */

        switch (fan->mode_reg) {
        case 0x21: // Fan 1
            val = 0x10;
            break;
        case 0x23: // Fan 2
            val = 0x20;
            break;
        case 0x25: // Fan 3
            val = 0x30;
            break;
        default:
            continue;
        }
        ec_write(fan->mode_reg, val);
        pr_info("ec_su_axb35: %s reset to AUTO mode\n", fan->name);
    }

    for (i = 0; i < ARRAY_SIZE(ec_fans); i++) {
        if (!IS_ERR(ec_fans[i].dev)) {
            device_remove_file(ec_fans[i].dev, &dev_attr_fan_rpm);
            device_remove_file(ec_fans[i].dev, &dev_attr_fan_mode);
            device_remove_file(ec_fans[i].dev, &dev_attr_fan_level);
            device_remove_file(ec_fans[i].dev, &dev_attr_fan_rampup_curve);
            device_remove_file(ec_fans[i].dev, &dev_attr_fan_rampdown_curve);
            if (ec_fans[i].duty_reg)
                device_remove_file(ec_fans[i].dev, &dev_attr_fan_duty);
            device_destroy(ec_class, MKDEV(MAJOR(ec_su_axb35_dev), i));
        }
    }

    if (!IS_ERR(ec_temp.dev)) {
        device_remove_file(ec_temp.dev, &dev_attr_temp_cur);
        device_remove_file(ec_temp.dev, &dev_attr_temp_min);
        device_remove_file(ec_temp.dev, &dev_attr_temp_max);
        device_destroy(ec_class,
                       MKDEV(MAJOR(ec_su_axb35_dev), ARRAY_SIZE(ec_fans)));
    }

    if (!IS_ERR(ec_apu.dev)) {
        device_remove_file(ec_apu.dev, &dev_attr_apu_power_mode);
        device_destroy(ec_class,
                       MKDEV(MAJOR(ec_su_axb35_dev), ARRAY_SIZE(ec_fans) + 1));
    }

    class_destroy(ec_class);
    unregister_chrdev_region(ec_su_axb35_dev, ARRAY_SIZE(ec_fans) + 2);
    pr_info("ec_su_axb35: Module unloaded\n");
}

module_init(ec_su_axb35_init);
module_exit(ec_su_axb35_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("loom@mopper.de");
MODULE_DESCRIPTION("Sixunited AXB35-02 Embedded Controller driver");
