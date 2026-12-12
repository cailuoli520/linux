// SPDX-License-Identifier: GPL-2.0-only
/* FUSB303 standalone CC controller. TYPE describes the local role. */
#include <linux/bitfield.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>

#define REG_ID		0x01
#define REG_TYPE_ID	0x02
#define REG_PORTROLE	0x03
#define REG_CTRL	0x04
#define REG_CTRL1	0x05
#define REG_MASK	0x0e
#define REG_MASK1	0x0f
#define REG_STATUS	0x11
#define REG_STATUS1	0x12
#define REG_TYPE	0x13
#define REG_INT		0x14
#define REG_INT1	0x15
#define INT_DISABLE	BIT(0)
#define CC_ENABLE	BIT(3)
#define ROLE_SINK	BIT(1)
#define STATUS_ATTACH	BIT(0)
#define STATUS_VBUS	BIT(3)
#define STATUS_CC	GENMASK(5, 4)
#define STATUS1_FAULT	BIT(1)
#define TYPE_SINK	BIT(4)

struct fusb303 {
	struct device *dev;
	struct regmap *map;
	struct usb_role_switch *sw;
	struct typec_port *port;
	struct typec_partner *partner;
	struct mutex lock;
};

static int fusb303_update(struct fusb303 *f)
{
	struct typec_partner_desc desc = {};
	u8 s[3];
	unsigned int cc;
	bool attached;
	int ret, err;

	ret = regmap_bulk_read(f->map, REG_STATUS, s, sizeof(s));
	cc = ret ? 0 : FIELD_GET(STATUS_CC, s[0]);
	attached = !ret && (cc == 1 || cc == 2) && (s[0] & STATUS_ATTACH) &&
		   (s[0] & STATUS_VBUS) && !(s[1] & STATUS1_FAULT) && s[2] == TYPE_SINK;
	/* Never convert VBUS alone, an accessory or an I2C error into a host request. */
	err = usb_role_switch_set_role(f->sw, attached ? USB_ROLE_DEVICE : USB_ROLE_NONE);
	if (err)
		return err;
	if (!attached) {
		if (f->partner) {
			typec_unregister_partner(f->partner);
			f->partner = NULL;
		}
		typec_set_orientation(f->port, TYPEC_ORIENTATION_NONE);
		return ret;
	}
	if (!f->partner) {
		struct typec_partner *partner = typec_register_partner(f->port, &desc);

		if (IS_ERR(partner))
			return PTR_ERR(partner);
		f->partner = partner;
	}
	typec_set_orientation(f->port, cc == 1 ? TYPEC_ORIENTATION_NORMAL : TYPEC_ORIENTATION_REVERSE);
	typec_set_data_role(f->port, TYPEC_DEVICE);
	typec_set_pwr_role(f->port, TYPEC_SINK);
	return 0;
}

static int fusb303_ack(struct fusb303 *f)
{
	unsigned int val;
	int ret;

	/* Both interrupt status registers are write-one-to-clear. */
	ret = regmap_read(f->map, REG_INT, &val);
	if (!ret && val)
		ret = regmap_write(f->map, REG_INT, val);
	if (!ret)
		ret = regmap_read(f->map, REG_INT1, &val);
	if (!ret && val)
		ret = regmap_write(f->map, REG_INT1, val);
	return ret;
}

static irqreturn_t fusb303_irq(int irq, void *data)
{
	struct fusb303 *f = data;
	int ret, state_ret;

	mutex_lock(&f->lock);
	ret = fusb303_ack(f);
	state_ret = fusb303_update(f);
	mutex_unlock(&f->lock);
	if (ret || state_ret)
		dev_err_ratelimited(f->dev, "CC update failed: ack %d, state %d\n", ret, state_ret);
	return IRQ_HANDLED;
}

static void fusb303_cleanup(void *data)
{
	struct fusb303 *f = data;

	regmap_update_bits(f->map, REG_CTRL, INT_DISABLE, INT_DISABLE);
	usb_role_switch_set_role(f->sw, USB_ROLE_NONE);
	if (f->partner)
		typec_unregister_partner(f->partner);
	typec_unregister_port(f->port);
	usb_role_switch_put(f->sw);
}

static const struct regmap_config fusb303_regmap = {
	.reg_bits = 8, .val_bits = 8, .max_register = REG_INT1,
};

static int fusb303_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fwnode_handle *connector;
	struct typec_capability cap = {};
	struct fusb303 *f;
	unsigned int id, type;
	int ret;

	if (client->irq <= 0)
		return -EINVAL;
	f = devm_kzalloc(dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->dev = dev;
	mutex_init(&f->lock);
	f->map = devm_regmap_init_i2c(client, &fusb303_regmap);
	if (IS_ERR(f->map))
		return PTR_ERR(f->map);
	ret = regmap_read(f->map, REG_ID, &id);
	if (!ret)
		ret = regmap_read(f->map, REG_TYPE_ID, &type);
	if (ret)
		return ret;
	if (id != 0x10 || type != 0x01)
		return -ENODEV;
	connector = device_get_named_child_node(dev, "connector");
	if (!connector)
		return -EINVAL;
	ret = typec_get_fw_cap(&cap, connector);
	if (ret || cap.type != TYPEC_PORT_SNK || cap.data != TYPEC_PORT_UFP) {
		ret = ret ?: -EOPNOTSUPP;
		goto put_connector;
	}
	f->sw = fwnode_usb_role_switch_get(connector);
	if (IS_ERR_OR_NULL(f->sw)) {
		ret = dev_err_probe(dev, f->sw ? PTR_ERR(f->sw) : -ENODEV, "USB role switch unavailable\n");
		goto put_connector;
	}
	cap.revision = 0x0120;
	cap.fwnode = connector;
	cap.orientation_aware = true;
	f->port = typec_register_port(dev, &cap);
	if (IS_ERR(f->port)) {
		ret = PTR_ERR(f->port);
		usb_role_switch_put(f->sw);
		goto put_connector;
	}
	ret = devm_add_action_or_reset(dev, fusb303_cleanup, f);
	if (ret)
		goto put_connector;
	/* Stay sink-only. Do not configure charger registers or source VBUS. */
	ret = regmap_update_bits(f->map, REG_CTRL, INT_DISABLE, INT_DISABLE);
	if (!ret)
		ret = regmap_update_bits(f->map, REG_PORTROLE, GENMASK(5, 0), ROLE_SINK);
	if (!ret)
		ret = regmap_update_bits(f->map, REG_CTRL1, CC_ENABLE, CC_ENABLE);
	if (!ret)
		ret = regmap_write(f->map, REG_MASK, BIT(3)); /* ignore autosink */
	if (!ret)
		ret = regmap_write(f->map, REG_MASK1, 0x6f);
	if (!ret)
		ret = fusb303_ack(f);
	if (!ret)
		ret = devm_request_threaded_irq(dev, client->irq, NULL, fusb303_irq,
					       IRQF_ONESHOT, dev_name(dev), f);
	if (!ret) {
		mutex_lock(&f->lock);
		ret = regmap_update_bits(f->map, REG_CTRL, INT_DISABLE, 0);
		if (!ret)
			ret = fusb303_update(f);
		mutex_unlock(&f->lock);
	}
put_connector:
	fwnode_handle_put(connector);
	return ret;
}

static const struct of_device_id fusb303_of_match[] = {
	{ .compatible = "onnn,fusb303" }, {},
};
MODULE_DEVICE_TABLE(of, fusb303_of_match);

static struct i2c_driver fusb303_driver = {
	.driver = { .name = "fusb303", .of_match_table = fusb303_of_match },
	.probe = fusb303_probe,
};
module_i2c_driver(fusb303_driver);
MODULE_DESCRIPTION("FUSB303 Type-C CC and USB peripheral role driver");
MODULE_LICENSE("GPL");
