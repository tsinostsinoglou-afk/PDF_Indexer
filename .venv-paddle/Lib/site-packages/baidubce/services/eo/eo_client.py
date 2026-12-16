# Copyright (c) 2014 Baidu.com, Inc. All Rights Reserved
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file
# except in compliance with the License. You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the
# License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND,
# either express or implied. See the License for the specific language governing permissions
# and limitations under the License.

"""
This module provides a client class for EO.
"""

import copy
import json
import logging
import baidubce

from baidubce import bce_base_client
from baidubce.auth import bce_v1_signer
from baidubce.http import bce_http_client
from baidubce.http import handler
from baidubce.http import http_content_types
from baidubce.http import http_headers
from baidubce.http import http_methods
from baidubce.exception import BceClientError
from baidubce.exception import BceServerError
from baidubce.utils import required
from baidubce import utils

_logger = logging.getLogger(__name__)


class EoClient(bce_base_client.BceBaseClient):
    """
    EoClient
    """
    prefix = b"/v2/geo"

    def __init__(self, config=None):
        bce_base_client.BceBaseClient.__init__(self, config)

    @required(tasks=list, site=str)
    def purge(self, tasks, site, config=None):
        """
        purge the cache of specified url or directory
        :param tasks: url or directory list to purge
        :type tasks: list
        :param site: the site of the purge tasks
        :type site: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['tasks'] = tasks
        body['site'] = site
        return self._send_request(
            http_methods.POST, '/cache/purge',
            config=config, body=json.dumps(body))

    @required(site=str)
    def list_purge_tasks(self, site, id=None, startTime=None,
                        endTime=None, type=None, marker=None, config=None):
        """
        query the status of purge tasks
        :param site: the site of the purge tasks
        :type site: string
        :param id: purge task id to query
        :type id: string
        :param startTime: query start time
        :type startTime: Timestamp
        :param endTime: query end time
        :type endTime: Timestamp
        :param type: purge type to query, 'url' or 'directory'
        :type type: string
        :param marker: 'nextMarker' get from last query
        :type marker: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        params = {}
        params['site'] = site
        params['id'] = id
        if startTime is not None:
            params['startTime'] = startTime

        if endTime is not None:
            params['endTime'] = endTime

        params['type'] = type
        params['marker'] = marker

        return self._send_request(
            http_methods.GET, '/cache/purge',
            params=params,
            config=config)

    @required(tasks=list, site=str)
    def prefetch(self, tasks, site, config=None):
        """
        prefetch the source of specified url from origin
        :param tasks: url list need prefetch
        :type tasks: list
        :param site: the site of the prefetch tasks
        :type site: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['tasks'] = tasks
        body['site'] = site
        return self._send_request(
            http_methods.POST,
            '/cache/prefetch',
            config=config, body=json.dumps(body))

    @required(site=str)
    def list_prefetch_tasks(self, site, id=None, startTime=None,
                            endTime=None, marker=None, config=None):
        """
        query the status of prefetch tasks
        :param site: the site of the prefetch tasks
        :type site: string
        :param id: prefetch task id to query
        :type id: string
        :param startTime: query start time
        :type startTime: Timestamp
        :param endTime: query end time
        :type endTime: Timestamp
        :param marker: 'nextMarker' get from last query
        :type marker: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        params = {}
        params['site'] = site
        params['id'] = id
        if startTime is not None:
            params['startTime'] = startTime

        if endTime is not None:
            params['endTime'] = endTime

        params['marker'] = marker

        return self._send_request(
            http_methods.GET, '/cache/prefetch',
            params=params,
            config=config)

    @required(site=str)
    def get_domain_log(self, site, startTime=None, endTime=None,
                       domainList=None, pageNo=None, pageSize=None, config=None):
        """
        get the download url of the offline log of one or more domains of a site
        :param site: the site of the domains
        :type site: string
        :param startTime: query start time
        :type startTime: Timestamp
        :param endTime: query end time
        :type endTime: Timestamp
        :param domainList: the domain list to query
        :type domainList: list
        :param pageNo: page number, default is 1
        :type pageNo: int
        :param pageSize: log number per page, default is 20
        :type pageSize: int
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        if startTime is not None:
            body['startTime'] = startTime

        if endTime is not None:
            body['endTime'] = endTime

        if domainList is not None:
            body['domainList'] = domainList

        if pageNo is not None:
            body['pageNo'] = pageNo

        if pageSize is not None:
            body['pageSize'] = pageSize

        return self._send_request(
            http_methods.POST, '/log',
            config=config, body=json.dumps(body))

    @required(metrics=list)
    def stat(self, metrics, startTime=None, endTime=None, showType=None,
             group=None, filter=None, limit=None, config=None):
        """
        query the statistic metrics of a site or domain
        :param metrics: metric type list, e.g. 'sum_bps', 'sum_flow', 'pv'
        :type metrics: list
        :param startTime: query start time
        :type startTime: Timestamp
        :param endTime: query end time
        :type endTime: Timestamp
        :param showType: show type, 'peak', 'time', 'sum' or 'top', default 'time'
        :type showType: string
        :param group: group fields, e.g. 'code', 'host', 'ip'
        :type group: list
        :param filter: filter items, each is a dict of key/value/operation
        :type filter: list
        :param limit: limit field, e.g. {'pageSize': 100}
        :type limit: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['metrics'] = metrics
        if startTime is not None:
            body['startTime'] = startTime

        if endTime is not None:
            body['endTime'] = endTime

        if showType is not None:
            body['showType'] = showType

        if group is not None:
            body['group'] = group

        if filter is not None:
            body['filter'] = filter

        if limit is not None:
            body['limit'] = limit

        return self._send_request(
            http_methods.POST, '/stat',
            config=config, body=json.dumps(body))

    @required(site=str, cacheTtl=list)
    def set_site_config(self, site, cacheTtl, config=None):
        """
        set the node cache config of a site
        :param site: the site to set config
        :type site: string
        :param cacheTtl: the cache rules of the node
        :type cacheTtl: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['cacheTtl'] = cacheTtl
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str)
    def get_site_config(self, site, config=None):
        """
        get the node cache config of a site
        :param site: the site to query
        :type site: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        return self._send_request(
            http_methods.GET,
            '/site/' + site + '/config',
            config=config)

    @required(site=str, keys=list)
    def get_site_config_items(self, site, keys, config=None):
        """
        get the specified config items of a site.
        :param site: the site to query
        :type site: string
        :param keys: the config item keys to return, in api style, e.g. ['cacheTtl']
        :type keys: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return: a dict mapping each requested key to its config value
        :rtype: dict
        """
        response = self.get_site_config(site, config=config)
        result = {}
        for key in keys:
            attr = utils.pythonize_name(key)
            if attr in response.__dict__:
                result[key] = response.__dict__[attr]
        return result

    @required(site=str, cacheKey=dict)
    def set_site_cache_key(self, site, cacheKey, config=None):
        """
        set the query string (cache key) config of a site
        :param site: the site to set config
        :type site: string
        :param cacheKey: the query string config, all fields are optional:
                         query - True to keep query args in cache key,
                                 False to ignore them,
                         ignore_case - True to ignore case,
                         exclude_args - the args to ignore, only valid when
                                        query is False,
                         include_args - the args to keep, only valid when
                                        query is False.
                         exclude_args and include_args can not be set together.
                         e.g. {'query': False, 'ignore_case': True,
                               'include_args': ['test1']}
        :type cacheKey: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['cacheKey'] = cacheKey
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, offlineMode=str)
    def set_site_offline_mode(self, site, offlineMode, config=None):
        """
        set the offline mode config of a site
        :param site: the site to set config
        :type site: string
        :param offlineMode: 'ON' to enable offline mode, 'OFF' to disable
        :type offlineMode: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['offlineMode'] = offlineMode
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, httpToHttpsEnabled=str)
    def set_site_https_redirect(self, site, httpToHttpsEnabled,
                                httpToHttpsCode=None, config=None):
        """
        set the force https redirect config of a site
        :param site: the site to set config
        :type site: string
        :param httpToHttpsEnabled: 'ON' to enable force https redirect, 'OFF' to disable
        :type httpToHttpsEnabled: string
        :param httpToHttpsCode: redirect status code, '301' or '302',
                                invalid when httpToHttpsEnabled is 'OFF'
        :type httpToHttpsCode: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['httpToHttpsEnabled'] = httpToHttpsEnabled
        if httpToHttpsCode is not None:
            body['httpToHttpsCode'] = httpToHttpsCode

        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, hsts=dict)
    def set_site_hsts(self, site, hsts, config=None):
        """
        set the hsts config of a site
        :param site: the site to set config
        :type site: string
        :param hsts: the hsts config
        :type hsts: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['hsts'] = hsts
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, clientMaxBodySize=str)
    def set_site_client_max_body_size(self, site, clientMaxBodySize, config=None):
        """
        set the max upload body size config of a site
        :param site: the site to set config
        :type site: string
        :param clientMaxBodySize: the max upload size
        :type clientMaxBodySize: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['clientMaxBodySize'] = clientMaxBodySize
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, compress=str, compressMethodArray=list)
    def set_site_compress(self, site, compress, compressMethodArray, config=None):
        """
        set the page compress config of a site
        :param site: the site to set config
        :type site: string
        :param compress: 'ON' to enable page compress, 'OFF' to disable
        :type compress: string
        :param compressMethodArray: the compress methods, e.g. ['gzip', 'br']
        :type compressMethodArray: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['compress'] = compress
        body['compressMethodArray'] = compressMethodArray
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, isa=str)
    def set_site_isa(self, site, isa, config=None):
        """
        set the intelligent acceleration config of a site
        :param site: the site to set config
        :type site: string
        :param isa: 'ON' to enable intelligent acceleration, 'OFF' to disable
        :type isa: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['isa'] = isa
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, cacheCodeTtl=list)
    def set_site_cache_code_ttl(self, site, cacheCodeTtl, config=None):
        """
        set the status code cache config of a site
        :param site: the site to set config
        :type site: string
        :param cacheCodeTtl: the status code cache rules, each item is a dict of
                             value/weight/overrideOrigin/ttl/type
        :type cacheCodeTtl: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['cacheCodeTtl'] = cacheCodeTtl
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, grpcOrigin=str)
    def set_site_grpc_origin(self, site, grpcOrigin, config=None):
        """
        set the grpc origin config of a site
        :param site: the site to set config
        :type site: string
        :param grpcOrigin: 'ON' to enable grpc origin, 'OFF' to disable
        :type grpcOrigin: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['grpcOrigin'] = grpcOrigin
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, http2Origin=str)
    def set_site_http2_origin(self, site, http2Origin, config=None):
        """
        set the http2 origin config of a site
        :param site: the site to set config
        :type site: string
        :param http2Origin: 'ON' to enable http2 origin, 'OFF' to disable
        :type http2Origin: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['http2Origin'] = http2Origin
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, pageRules=list)
    def set_site_page_rules(self, site, pageRules, config=None):
        """
        set the rule engine config of a site.
        Note: this is a full-replace interface, the existing rules must be
        included together, otherwise they will be overwritten.
        :param site: the site to set config
        :type site: string
        :param pageRules: the rule engine config, each item is a PageRule dict of
                          name/status/rules/config
        :type pageRules: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['pageRules'] = pageRules
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, http2Disable=str)
    def set_site_http2_disable(self, site, http2Disable, config=None):
        """
        set the http2 config of a site.
        Note: 'ON' means disable http2, 'OFF' means enable http2.
        :param site: the site to set config
        :type site: string
        :param http2Disable: 'ON' to disable http2, 'OFF' to enable http2
        :type http2Disable: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['http2Disable'] = http2Disable
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, http3=dict)
    def set_site_http3(self, site, http3, config=None):
        """
        set the http3 config of a site
        :param site: the site to set config
        :type site: string
        :param http3: the http3 config, e.g. {'enable': True}
        :type http3: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['http3'] = http3
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, originRequest=dict)
    def set_site_origin_request(self, site, originRequest, config=None):
        """
        set the origin request header config of a site.
        :param site: the site to set config
        :type site: string
        :param originRequest: the origin request header config
        :type originRequest: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['originRequest'] = originRequest
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, clientResponse=dict)
    def set_site_client_response(self, site, clientResponse, config=None):
        """
        set the client response header config of a site.
        :param site: the site to set config
        :type site: string
        :param clientResponse: the client response header config
        :type clientResponse: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['clientResponse'] = clientResponse
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, clientCacheTtl=dict)
    def set_site_client_cache_ttl(self, site, clientCacheTtl, config=None):
        """
        set the browser cache ttl config of a site.
        :param site: the site to set config
        :type site: string
        :param clientCacheTtl: the browser cache ttl config
        :type clientCacheTtl: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['clientCacheTtl'] = clientCacheTtl
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, webSocket=dict)
    def set_site_web_socket(self, site, webSocket, config=None):
        """
        set the websocket config of a site.
        :param site: the site to set config
        :type site: string
        :param webSocket: the websocket config
        :type webSocket: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['webSocket'] = webSocket
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str)
    def set_site_ssl(self, site, sslProtocols, sslMode,
                     sslCipherList=None, config=None):
        """
        set the ssl/tls config of a site.
        Pass None for sslProtocols and sslMode to turn off the config.
        :param site: the site to set config
        :type site: string
        :param sslProtocols: the ssl/tls versions, must be continuous versions
        :type sslProtocols: list or None
        :param sslMode: the cipher suite mode, 'all', 'strong' or 'custom'
        :type sslMode: string or None
        :param sslCipherList: the cipher suite list separated by ':'
        :type sslCipherList: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['sslProtocols'] = sslProtocols
        body['sslMode'] = sslMode
        if sslCipherList is not None:
            body['sslCipherList'] = sslCipherList

        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, ocsp=str)
    def set_site_ocsp(self, site, ocsp, config=None):
        """
        set the ocsp config of a site
        :param site: the site to set config
        :type site: string
        :param ocsp: 'ON' to enable ocsp, 'OFF' to disable
        :type ocsp: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['ocsp'] = ocsp
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, realIp=dict)
    def set_site_real_ip(self, site, realIp, config=None):
        """
        set the real ip config of a site
        :param site: the site to set config
        :type site: string
        :param realIp: the real ip config, name is 'True-Client-Ip' or
                       'X-Real-IP', required when enabled is True
        :type realIp: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['realIp'] = realIp
        return self._send_request(
            http_methods.PUT,
            '/site/' + site + '/config',
            config=config, body=json.dumps(body))

    @required(site=str, object=str, enabled=bool, type=str,
              threshold=str, action=str)
    def update_limit_consumption(self, site, object, enabled, type, threshold,
                                 statisticalCycle=None, action='stop', config=None):
        """
        set the usage limit (limit consumption) of a site or domain
        :param site: the site name
        :type site: string
        :param object: the effective object, 'site' for the site, otherwise a
                       domain of the site
        :type object: string
        :param enabled: True to enable the usage limit, False to disable
        :type enabled: bool
        :param type: the detection type, 'flow', 'bandwidth' or 'pv'
        :type type: string
        :param threshold: the detection threshold, unit differs by type
        :type threshold: string
        :param statisticalCycle: the detection cycle in seconds, required when
                                 enabled is True, '300', '3600' or '86400'
        :type statisticalCycle: int
        :param action: the action when threshold is reached, fixed 'stop'
        :type action: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        body['object'] = object
        body['enabled'] = enabled
        body['type'] = type
        body['threshold'] = threshold
        body['action'] = action
        if statisticalCycle is not None:
            body['statisticalCycle'] = statisticalCycle

        return self._send_request(
            http_methods.POST, '/limit-consumption',
            params={'action': 'update'},
            config=config, body=json.dumps(body))

    @required(site=str)
    def query_limit_consumption(self, site, object=None, pageNo=None,
                                pageSize=None, config=None):
        """
        query the usage limit (limit consumption) of a site
        :param site: the site name
        :type site: string
        :param object: the filter object, only a domain is supported
        :type object: string
        :param pageNo: page number, default is 1
        :type pageNo: int
        :param pageSize: page size, default is 10
        :type pageSize: int
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        if object is not None:
            body['object'] = object

        if pageNo is not None:
            body['pageNo'] = pageNo

        if pageSize is not None:
            body['pageSize'] = pageSize

        return self._send_request(
            http_methods.POST, '/limit-consumption',
            params={'action': 'query'},
            config=config, body=json.dumps(body))

    @required(site=str, object=str)
    def delete_limit_consumption(self, site, object, config=None):
        """
        delete the usage limit (limit consumption) of a site or domain
        :param site: the site name
        :type site: string
        :param object: the effective object, 'site' for the site, otherwise a
                       domain of the site
        :type object: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        body['object'] = object
        return self._send_request(
            http_methods.POST, '/limit-consumption',
            params={'action': 'delete'},
            config=config, body=json.dumps(body))

    @required(site=str, originPool=dict)
    def create_origin_pool(self, site, originPool, config=None):
        """
        create an origin pool of a site
        :param site: the site name
        :type site: string
        :param originPool: the origin pool config, a dict of name/originConfig
        :type originPool: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        body['originPool'] = originPool
        return self._send_request(
            http_methods.POST, '/origin-pool',
            params={'action': 'create'},
            config=config, body=json.dumps(body))

    @required(site=str)
    def query_origin_pool(self, site, name=None, originPoolId=None,
                          pageNo=None, pageSize=None, config=None):
        """
        query the origin pools of a site
        :param site: the site name
        :type site: string
        :param name: the origin pool name
        :type name: string
        :param originPoolId: the origin pool id
        :type originPoolId: string
        :param pageNo: page number, default is 1
        :type pageNo: int
        :param pageSize: page size, default is 10
        :type pageSize: int
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        if name is not None:
            body['name'] = name

        if originPoolId is not None:
            body['originPoolId'] = originPoolId

        if pageNo is not None:
            body['pageNo'] = pageNo

        if pageSize is not None:
            body['pageSize'] = pageSize

        return self._send_request(
            http_methods.POST, '/origin-pool',
            params={'action': 'query'},
            config=config, body=json.dumps(body))

    @required(site=str, originPoolId=str, originPool=dict)
    def update_origin_pool(self, site, originPoolId, originPool, config=None):
        """
        update an origin pool of a site
        :param site: the site name
        :type site: string
        :param originPoolId: the origin pool id
        :type originPoolId: string
        :param originPool: the origin pool config, a dict of name/originConfig
        :type originPool: dict
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        body['originPoolId'] = originPoolId
        body['originPool'] = originPool
        return self._send_request(
            http_methods.POST, '/origin-pool',
            params={'action': 'update'},
            config=config, body=json.dumps(body))

    @required(site=str, originPoolId=str)
    def delete_origin_pool(self, site, originPoolId, config=None):
        """
        delete an origin pool of a site
        :param site: the site name
        :type site: string
        :param originPoolId: the origin pool id
        :type originPoolId: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['site'] = site
        body['originPoolId'] = originPoolId
        return self._send_request(
            http_methods.POST, '/origin-pool',
            params={'action': 'delete'},
            config=config, body=json.dumps(body))

    @required(siteId=int, name=str, dispatchMode=str, sessionMode=str,
              detectConfig=dict, originPoolIds=list)
    def create_load_balance(self, siteId, name, dispatchMode, sessionMode,
                            detectConfig, originPoolIds, weights=None,
                            fallbackOriginPoolId=None, config=None):
        """
        create a load balance of a site
        :param siteId: the site id
        :type siteId: int
        :param name: the load balance name
        :type name: string
        :param dispatchMode: the dispatch mode, 'priority_mode' or 'weight_mode'
        :type dispatchMode: string
        :param sessionMode: the session mode, 'IP' or 'OFF'
        :type sessionMode: string
        :param detectConfig: the health detect config
        :type detectConfig: dict
        :param originPoolIds: the origin pool id list
        :type originPoolIds: list
        :param weights: the origin pool weights, required when dispatchMode is
                        'weight_mode', in the same order as originPoolIds
        :type weights: list
        :param fallbackOriginPoolId: the fallback origin pool id
        :type fallbackOriginPoolId: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['siteId'] = siteId
        body['name'] = name
        body['dispatchMode'] = dispatchMode
        body['sessionMode'] = sessionMode
        body['detectConfig'] = detectConfig
        body['originPoolIds'] = originPoolIds
        if weights is not None:
            body['weights'] = weights

        if fallbackOriginPoolId is not None:
            body['fallbackOriginPoolId'] = fallbackOriginPoolId

        return self._send_request(
            http_methods.POST, '/load-balance',
            config=config, body=json.dumps(body))

    @required(siteId=int)
    def query_load_balance(self, siteId, name=None, id=None, fetchAll=None,
                           pageNo=None, pageSize=None, config=None):
        """
        query the load balances of a site
        :param siteId: the site id
        :type siteId: int
        :param name: the load balance name
        :type name: string
        :param id: the load balance id
        :type id: string
        :param fetchAll: True to fetch all, False or None for paged query
        :type fetchAll: bool
        :param pageNo: page number, default is 1
        :type pageNo: int
        :param pageSize: page size, default is 10
        :type pageSize: int
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        params = {}
        params['siteId'] = siteId
        if name is not None:
            params['name'] = name

        if id is not None:
            params['id'] = id

        if fetchAll is not None:
            params['fetchAll'] = fetchAll

        if pageNo is not None:
            params['pageNo'] = pageNo

        if pageSize is not None:
            params['pageSize'] = pageSize

        return self._send_request(
            http_methods.GET, '/load-balance',
            params=params,
            config=config)

    @required(id=str, siteId=int, name=str, dispatchMode=str, sessionMode=str,
              detectConfig=dict, originPoolIds=list)
    def update_load_balance(self, id, siteId, name, dispatchMode, sessionMode,
                            detectConfig, originPoolIds, weights=None,
                            fallbackOriginPoolId=None, config=None):
        """
        update a load balance of a site
        :param id: the load balance id to update
        :type id: string
        :param siteId: the site id
        :type siteId: int
        :param name: the load balance name
        :type name: string
        :param dispatchMode: the dispatch mode, 'priority_mode' or 'weight_mode'
        :type dispatchMode: string
        :param sessionMode: the session mode, 'IP' or 'OFF'
        :type sessionMode: string
        :param detectConfig: the health detect config
        :type detectConfig: dict
        :param originPoolIds: the origin pool id list
        :type originPoolIds: list
        :param weights: the origin pool weights, required when dispatchMode is
                        'weight_mode', in the same order as originPoolIds
        :type weights: list
        :param fallbackOriginPoolId: the fallback origin pool id
        :type fallbackOriginPoolId: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['siteId'] = siteId
        body['name'] = name
        body['dispatchMode'] = dispatchMode
        body['sessionMode'] = sessionMode
        body['detectConfig'] = detectConfig
        body['originPoolIds'] = originPoolIds
        if weights is not None:
            body['weights'] = weights

        if fallbackOriginPoolId is not None:
            body['fallbackOriginPoolId'] = fallbackOriginPoolId

        return self._send_request(
            http_methods.PUT,
            '/load-balance/' + id,
            config=config, body=json.dumps(body))

    @required(id=str, siteId=int)
    def delete_load_balance(self, id, siteId, config=None):
        """
        delete a load balance of a site
        :param id: the load balance id to delete
        :type id: string
        :param siteId: the site id
        :type siteId: int
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['siteId'] = siteId
        return self._send_request(
            http_methods.DELETE,
            '/load-balance/' + id,
            config=config, body=json.dumps(body))

    @required(domain=str, siteId=int)
    def create_domain(self, domain, siteId, originConfig=None, originPoolId=None,
                      upstreamProtocol=None, ipv6Dispatch=None, httpPort=None,
                      httpsPort=None, loadBalanceId=None, config=None):
        """
        create an accelerated domain of a site
        :param domain: the accelerated domain
        :type domain: string
        :param siteId: the site id
        :type siteId: int
        :param originConfig: the origin config list
        :type originConfig: list
        :param originPoolId: the origin pool id used as origin
        :type originPoolId: string
        :param upstreamProtocol: the upstream protocol, 'http', 'https' or '*',
                                 required when using origin pool or load balance
        :type upstreamProtocol: string
        :param ipv6Dispatch: the ipv6 config, e.g. {'enable': 'ON'}
        :type ipv6Dispatch: dict
        :param httpPort: the http upstream port
        :type httpPort: int
        :param httpsPort: the https upstream port
        :type httpsPort: int
        :param loadBalanceId: the load balance id used as origin
        :type loadBalanceId: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['domain'] = domain
        body['siteId'] = siteId
        if originConfig is not None:
            body['originConfig'] = originConfig

        if originPoolId is not None:
            body['originPoolId'] = originPoolId

        if upstreamProtocol is not None:
            body['upstreamProtocol'] = upstreamProtocol

        if ipv6Dispatch is not None:
            body['ipv6Dispatch'] = ipv6Dispatch

        if httpPort is not None:
            body['httpPort'] = httpPort

        if httpsPort is not None:
            body['httpsPort'] = httpsPort

        if loadBalanceId is not None:
            body['loadBalanceId'] = loadBalanceId

        return self._send_request(
            http_methods.POST, '/domain',
            params={'action': 'create'},
            config=config, body=json.dumps(body))

    def query_domains_with_config(self, siteId=None, keyword=None, status=None,
                                  pageNo=None, pageSize=None, config=None):
        """
        query the accelerated domain list with simple config
        :param siteId: the site id
        :type siteId: int
        :param keyword: the keyword for fuzzy domain query
        :type keyword: string
        :param status: the domain status filter, default 'ALL'
        :type status: string
        :param pageNo: page number, default is 1
        :type pageNo: int
        :param pageSize: page size, default is 10
        :type pageSize: int
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        if siteId is not None:
            body['siteId'] = siteId

        if keyword is not None:
            body['keyword'] = keyword

        if status is not None:
            body['status'] = status

        if pageNo is not None:
            body['pageNo'] = pageNo

        if pageSize is not None:
            body['pageSize'] = pageSize

        return self._send_request(
            http_methods.POST, '/domain',
            params={'action': 'queryDomainsWithConfig'},
            config=config, body=json.dumps(body))

    @required(config=dict)
    def update_domain_config(self, config, site=None, domain=None,
                             domains=None, request_config=None):
        """
        update the config of accelerated domains
        :param config: the config to update
        :type config: dict
        :param site: the site the domain belongs to
        :type site: string
        :param domain: the accelerated domain, higher priority than domains
        :type domain: string
        :param domains: the domain list for batch config, only cert config
                        is supported in batch
        :type domains: list
        :param request_config: None
        :type request_config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['config'] = config
        if site is not None:
            body['site'] = site

        if domain is not None:
            body['domain'] = domain

        if domains is not None:
            body['domains'] = domains

        return self._send_request(
            http_methods.POST, '/domain/config',
            params={'action': 'update'},
            config=request_config, body=json.dumps(body))

    @required(domain=str)
    def query_domain_config(self, domain, config=None):
        """
        query the config of an accelerated domain
        :param domain: the accelerated domain
        :type domain: string
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        body['domain'] = domain
        return self._send_request(
            http_methods.POST, '/domain/config',
            params={'action': 'query'},
            config=config, body=json.dumps(body))

    def start_domain(self, domain=None, domains=None, config=None):
        """
        start accelerated domains. Pass either domain or domains.
        :param domain: a single accelerated domain, higher priority than domains
        :type domain: string
        :param domains: the domain list to start
        :type domains: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        if domain is not None:
            body['domain'] = domain

        if domains is not None:
            body['domains'] = domains

        return self._send_request(
            http_methods.POST, '/domain',
            params={'action': 'start'},
            config=config, body=json.dumps(body))

    def stop_domain(self, domain=None, domains=None, config=None):
        """
        stop accelerated domains. Pass either domain or domains.
        :param domain: a single accelerated domain, higher priority than domains
        :type domain: string
        :param domains: the domain list to stop
        :type domains: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        if domain is not None:
            body['domain'] = domain

        if domains is not None:
            body['domains'] = domains

        return self._send_request(
            http_methods.POST, '/domain',
            params={'action': 'stop'},
            config=config, body=json.dumps(body))

    def delete_domain(self, domain=None, domains=None, config=None):
        """
        delete accelerated domains. Pass either domain or domains.
        :param domain: a single accelerated domain, higher priority than domains
        :type domain: string
        :param domains: the domain list to delete
        :type domains: list
        :param config: None
        :type config: baidubce.BceClientConfiguration

        :return:
        :rtype: baidubce.bce_response.BceResponse
        """
        body = {}
        if domain is not None:
            body['domain'] = domain

        if domains is not None:
            body['domains'] = domains

        return self._send_request(
            http_methods.POST, '/domain',
            params={'action': 'delete'},
            config=config, body=json.dumps(body))

    @staticmethod
    def _merge_config(self, config):
        if config is None:
            return self.config
        else:
            new_config = copy.copy(self.config)
            new_config.merge_non_none_values(config)
            return new_config

    def _send_request(
            self, http_method, path,
            body=None, headers=None, params=None,
            config=None,
            body_parser=None):
        config = self._merge_config(self, config)
        if body_parser is None:
            body_parser = handler.parse_json

        return bce_http_client.send_request(
            config, bce_v1_signer.sign, [handler.parse_error, body_parser],
            http_method, utils.append_uri(EoClient.prefix, path), body, headers, params)
