#pragma once

#include <QObject>
#include <QQmlEngine>

// Same as XrFovf
struct field_of_view
{
	Q_GADGET
	Q_PROPERTY(float angleLeft READ getAngleLeft WRITE setAngleLeft)
	Q_PROPERTY(float angleRight READ getAngleRight WRITE setAngleRight)
	Q_PROPERTY(float angleUp READ getAngleUp WRITE setAngleUp)
	Q_PROPERTY(float angleDown READ getAngleDown WRITE setAngleDown)
	QML_VALUE_TYPE(field_of_view)
public:
	float angleLeft;
	float angleRight;
	float angleUp;
	float angleDown;

	float getAngleLeft() const
	{
		return angleLeft;
	}

	float getAngleRight() const
	{
		return angleRight;
	}

	float getAngleUp() const
	{
		return angleUp;
	}

	float getAngleDown() const
	{
		return angleDown;
	}

	void setAngleLeft(float value)
	{
		angleLeft = value;
	}

	void setAngleRight(float value)
	{
		angleRight = value;
	}

	void setAngleUp(float value)
	{
		angleUp = value;
	}

	void setAngleDown(float value)
	{
		angleDown = value;
	}
};

// Headset battery: matches the D-Bus "Battery" (bbd) property (present, charging, charge[0..1]).
struct battery_status
{
	Q_GADGET
	Q_PROPERTY(bool present READ getPresent WRITE setPresent)
	Q_PROPERTY(bool charging READ getCharging WRITE setCharging)
	Q_PROPERTY(double charge READ getCharge WRITE setCharge)
	QML_VALUE_TYPE(battery_status)
public:
	bool present;
	bool charging;
	double charge;

	bool getPresent() const
	{
		return present;
	}

	bool getCharging() const
	{
		return charging;
	}

	double getCharge() const
	{
		return charge;
	}

	void setPresent(bool value)
	{
		present = value;
	}

	void setCharging(bool value)
	{
		charging = value;
	}

	void setCharge(double value)
	{
		charge = value;
	}
};
