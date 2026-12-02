#pragma once

#include <Arduino.h>
#include <vector>
#include "AirportInfo.h"

struct FlightInfo
{
    // Flight identifiers
    String ident;
    String ident_icao;

    // Operator
    String operator_code;
    String operator_icao;
    String operator_iata;

    // Route
    AirportInfo origin;
    AirportInfo destination;

    // Aircraft
    String aircraft_code;
    String aircraft_manufacturer;
    String aircraft_model;
    String aircraft_icon_class;

    // Human-friendly display strings
    String airline_display_name_full;

    // Live telemetry (populated from OpenSky state vectors in Area mode, or from
    // AeroAPI last_position in Flights mode).
    //
    // ONE encoding of absence, the one utils/ServerJson.h documents and
    // test_serverjson.cpp pins: NAN for numerics, empty String for text. Every
    // render site gates on NAN.
    double altitude_ft = NAN;       // barometric/geo altitude in feet
    double groundspeed_kt = NAN;    // ground speed in knots
    double heading_deg = NAN;       // track/heading in degrees from north
    double vertical_rate_fpm = NAN; // climb (+) / descent (-) in feet per minute
    bool is_helicopter = false;     // from ADS-B emitter category (rotorcraft)
    bool is_private = false;        // positive signal: no operator + registration-shaped callsign
    bool is_cargo = false;          // operator_icao is a known freight operator
    double distance_km = NAN;       // distance from configured center (Area mode)
    double lat = NAN;               // aircraft position (Area mode)
    double lon = NAN;
};
