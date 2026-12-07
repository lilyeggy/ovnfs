//go:build !linux && !darwin

package main

import "errors"

var errHookPlatform = errors.New("the SHM hook is supported on macOS and Linux only")

func hookTrampoline(string) (string, error)         { return "", errHookPlatform }
func eligibleHookExecutable(string) (string, error) { return "", errHookPlatform }
func checkHookLibrary(string, string) error         { return errHookPlatform }
